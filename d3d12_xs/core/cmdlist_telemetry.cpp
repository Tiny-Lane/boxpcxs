#include "d3d12_xs_internal.h"
#include "cmdlist_telemetry.h"
#include "queue_state/queue_execution_metrics.h"
#include "translated_gfx/translated_gfx_internal.h"
#include "../scarlett_command_allocator.h"
#include "../scarlett_fence.h"
#include "../scarlett_gpu_shared_memory.h"
#include "../hwrt/scarlett_hwrt.h"
#include "../memory/scarlett_texture_readback.h"
#include "../memory/scarlett_translated_page_directory.h"
#include "../translated/graphics_warm_record.h"
#include "../translated/menu_pso_prewarm.h"
#include "../translated/translated_depth_plane_blit.h"
#include "../translated/translated_graphics_bridge.h"
#include "../translated/translated_indirect_clamp.h"
#include "../translated/translated_root_signature_cache.h"
#include "uma/uma_buffer_refresh.h"
#include "../../common/pc_compat_config.h"
#include "../../xmem/xmem_region_metadata.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace pc_compat::d3d12_internal {

UINT64 GetNativeGraphicsIndirectChunkCount() noexcept;
void GetTranslatedGraphicsTelemetryWithSkipBreakdown(
    UINT64& execIndexed, UINT64& execInstanced, UINT64& execMesh, UINT64& noOverlay,
    pc_compat::translated_gfx::TranslatedGraphicsSkipBreakdown& breakdown) noexcept;
void FormatTranslatedIndirectSkipSummary(char* outBuf, size_t outBufBytes) noexcept;
void GetTranslatedGfxTableResolveErrorCounts(UINT64& outOom, UINT64& outInv) noexcept;
UINT64 GetGraphicsStableCrossEpochHits() noexcept;
UINT64 GetSrvWriteDedupHits() noexcept;
bool FormatTableUmaProfile(char* outBuf, size_t outBufBytes, double msPerTick) noexcept;
bool FormatQueryPredicationTelemetry(char* outBuf, size_t outBufBytes) noexcept;

namespace cmdlist3d {
bool FormatUmaMemoryDomainTelemetry(char* outBuf, size_t outBufBytes) noexcept;
} // namespace cmdlist3d

using namespace cmdlist_telemetry;
using namespace cmdlist_support;

namespace {
constinit std::atomic_bool g_telemetryProcessTerminating{false};
static_assert(std::atomic_bool::is_always_lock_free);
} // namespace

namespace cmdlist_telemetry {

void NoteProcessTermination() noexcept
{
    g_telemetryProcessTerminating.store(true, std::memory_order_release);
}

UmaCopySyncTelemetry g_umaCopySyncTelemetry{};
OpenListOptTelemetry g_openListOptTelemetry{};

bool IsPhaseProfileEnabledFast() noexcept
{
    // Enabled() already caches known env vars.
    return Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE");
}

bool IsTraceListIdentityEnabledFast() noexcept
{
    return Enabled(L"PC_COMPAT_D3D12_TRACE_LIST_IDENTITY");
}

} // namespace cmdlist_telemetry

namespace {

struct QuadMaskAuditConfig {
    bool enabled = false;
    uintptr_t callerRva = 0u;
};

const QuadMaskAuditConfig& GetQuadMaskAuditConfig() noexcept
{
    static const auto config = []() noexcept -> QuadMaskAuditConfig {
        wchar_t value[11]{};
        const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_QUAD_MASK_AUDIT", value, ARRAYSIZE(value));
        if (len == 1u && value[0] == L'1') return {true};
        if (len < 3u || len >= ARRAYSIZE(value) || value[0] != L'0' ||
            (value[1] != L'x' && value[1] != L'X')) return {};
        wchar_t* end = nullptr;
        const auto rva = std::wcstoul(value + 2, &end, 16);
        return rva && end == value + len ? QuadMaskAuditConfig{true, rva} : QuadMaskAuditConfig{};
    }();
    return config;
}

struct QuadMaskDrawKey {
    uintptr_t callerRva = 0u;
    const void* titlePso = nullptr;
    ID3D12PipelineState* nativePso = nullptr;
    UINT64 mask = 0u;
    TranslatedGraphicsOperation operation{};
    bool indirect = false;
    bool operator==(const QuadMaskDrawKey&) const noexcept = default;
};

struct QuadMaskDrawSample {
    QuadMaskDrawKey key;
    UINT64 frame = 0u;
    UINT64 list = 0u;
    UINT64 generation = 0u;
    UINT scene3dFrame = 0u;
    UINT samples = 0u;
    UINT bakedMask = 0u;
    UINT rtvCount = 0u;
    DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;
    std::array<DXGI_FORMAT, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvs{};
    std::array<UINT, 4> fields{};
    bool hasPs = false;
    bool psOperationsKnown = false;
    bool psWritesUav = false;
    translated_gfx::warm::Sha primary{}, pixel{};
};

struct QuadMaskAuditTotals {
    std::atomic<UINT64> recorded{0u};
    std::atomic<UINT64> overrides{0u};
    std::atomic<UINT64> mixed{0u};
};

std::array<QuadMaskAuditTotals, 2> g_quadMaskTotals{};
SrwLock g_quadMaskLock;
std::array<QuadMaskDrawSample, 32> g_quadMaskSamples{};
std::atomic<size_t> g_quadMaskSampleCount{0u};

const char* QuadMaskOperationName(TranslatedGraphicsOperation operation) noexcept
{
    switch (operation) {
    case TranslatedGraphicsOperation::DrawIndexed: return "draw_indexed";
    case TranslatedGraphicsOperation::DrawInstanced: return "draw_instanced";
    case TranslatedGraphicsOperation::DispatchMesh: return "dispatch_mesh";
    }
    return "unknown";
}

template<class Append>
void AppendQuadMaskAudit(char (&line)[1024], Append&& appendFmt)
{
    const auto& config = GetQuadMaskAuditConfig();
    if (!config.enabled) return;

    decltype(g_quadMaskSamples) snapshot;
    size_t count = 0u;
    {
        SrwSharedGuard lock(g_quadMaskLock);
        count = g_quadMaskSampleCount.load(std::memory_order_relaxed);
        std::copy_n(g_quadMaskSamples.begin(), count, snapshot.begin());
    }
    const auto load = [](const std::atomic<UINT64>& value) {
        return static_cast<unsigned long long>(value.load(std::memory_order_relaxed));
    };
    const auto& direct = g_quadMaskTotals[0];
    const auto& indirect = g_quadMaskTotals[1];
    appendFmt(std::snprintf(line, sizeof(line),
        "[pc_compat][quad_mask_audit] caller_filter=0x%llX "
        "direct(recorded=%llu overrides=%llu mixed=%llu) "
        "indirect_batches(recorded=%llu overrides=%llu mixed=%llu) distinct_samples=%zu\n",
        static_cast<unsigned long long>(config.callerRva),
        load(direct.recorded), load(direct.overrides), load(direct.mixed),
        load(indirect.recorded), load(indirect.overrides), load(indirect.mixed), count));
    for (size_t i = 0u; i < count; ++i) {
        const auto& sample = snapshot[i];
        const auto& key = sample.key;
        const auto primary = translated_gfx::warm::Hex(sample.primary);
        const auto pixel = sample.hasPs ? translated_gfx::warm::Hex(sample.pixel) : "-";
        appendFmt(std::snprintf(line, sizeof(line),
            "[pc_compat][quad_mask_draw] path=%s_%s callerRva=0x%llX frame=%llu scene3d_frame=%u "
            "list=%llu generation=%llu titlePso=%p nativePso=%p mask=0x%016llX fields=%04X,%04X,%04X,%04X "
            "samples=%u bakedMask=0x%08X numRtvs=%u rtvFormats=%u,%u,%u,%u,%u,%u,%u,%u dsvFormat=%u "
            "hasPs=%u psOpsKnown=%u psWritesUav=%u primarySha=%s psSha=%s\n",
            key.indirect ? "indirect" : "direct", QuadMaskOperationName(key.operation),
            static_cast<unsigned long long>(key.callerRva), static_cast<unsigned long long>(sample.frame),
            sample.scene3dFrame, static_cast<unsigned long long>(sample.list),
            static_cast<unsigned long long>(sample.generation), key.titlePso,
            static_cast<void*>(key.nativePso), static_cast<unsigned long long>(key.mask),
            sample.fields[0], sample.fields[1], sample.fields[2], sample.fields[3], sample.samples,
            sample.bakedMask, sample.rtvCount, static_cast<UINT>(sample.rtvs[0]),
            static_cast<UINT>(sample.rtvs[1]), static_cast<UINT>(sample.rtvs[2]),
            static_cast<UINT>(sample.rtvs[3]), static_cast<UINT>(sample.rtvs[4]),
            static_cast<UINT>(sample.rtvs[5]), static_cast<UINT>(sample.rtvs[6]),
            static_cast<UINT>(sample.rtvs[7]), static_cast<UINT>(sample.dsv),
            sample.hasPs ? 1u : 0u, sample.psOperationsKnown ? 1u : 0u,
            sample.psWritesUav ? 1u : 0u, primary.c_str(), pixel.c_str()));
    }
}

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
    std::wstring path;
    (void)pc_compat::ReadEnvString(L"PC_COMPAT_TELEMETRY_FILE", path);
    return path;
}

const std::wstring& GetTelemetryFilePathCachedRef() noexcept
{
    static const shutdown_detail::ProcessTerminationStorage<std::wstring> s_path(
        g_telemetryProcessTerminating, []() noexcept { return ReadTelemetryFilePathUncached(); });
    return s_path.Get();
}

const std::wstring& ResolveTelemetryFilePath(std::wstring& uncachedStorage) noexcept
{
    static_cast<void>(uncachedStorage);
    return GetTelemetryFilePathCachedRef();
}

bool TelemetryFileEnabled() noexcept
{
    static const bool s_enabled = !GetTelemetryFilePathCachedRef().empty();
    return s_enabled;
}

struct FrameSeriesTotals {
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

struct FrameTimingSeries : FrameSeriesTotals {
    static constexpr size_t kCapacity = 16384u;
    std::array<float, kCapacity> dtSamples{};
    size_t writeIndex = 0u;
    size_t filledCount = 0u;

    void Reset() noexcept
    {
        writeIndex = 0u;
        filledCount = 0u;
        static_cast<FrameSeriesTotals&>(*this) = {};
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

struct FrameSeriesSnapshot : FrameSeriesTotals {
    std::vector<float> samples;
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

void AppendFramewaitsTelemetryLine(std::string& out);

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
        std::atomic<UINT64> importedCopies{0ull};
        std::atomic<UINT64> importedCopyBytes{0ull};
        std::atomic<UINT64> frameMarkers{0ull};
        std::atomic<UINT64> deferredByReason[8]{};
        std::atomic<UINT64> completions{0ull};
        std::atomic<UINT64> timestamps{0ull};
        UINT64 pad_[4]{};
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
    void NoteSubmittedImportedCopies(UINT64 count, UINT64 bytes) noexcept {
        auto& stripe = CurrentStripe();
        stripe.importedCopies.fetch_add(count, std::memory_order_relaxed);
        stripe.importedCopyBytes.fetch_add(bytes, std::memory_order_relaxed);
    }
    void IncFrameMarkers() noexcept { CurrentStripe().frameMarkers.fetch_add(1ull, std::memory_order_relaxed); }
    void IncDeferredFrameValue(std::uint8_t reason) noexcept
    {
        if (reason < 8u) {
            CurrentStripe().deferredByReason[reason].fetch_add(1ull, std::memory_order_relaxed);
        }
    }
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
            // PresentX classifies this frame; Close draw counts only supplement its totals.
            if (isScene3dActive) {
                if (!first3dFlushTriggered_) {
                    first3dFlushTriggered_ = true;
                    isFirst3d = true;
                }
                scene3dFrames_.Record(dtMs, presMs, reclaimMs, effective3dDraws);
                if (TelemetryFileEnabled() && IsPhaseProfileEnabledFast()) {
                    RecordFrameExecutionLocked(now, dtMs, effective3dDraws);
                }
            }
            Record3dGapLocked(isScene3dActive, dtMs);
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

            const auto ull = [](auto v) noexcept { return static_cast<unsigned long long>(v); };
            const auto loadUll = [](const auto& a) noexcept {
                return static_cast<unsigned long long>(a.load(std::memory_order_relaxed));
            };
            const auto ticksMs = [&](UINT64 t) noexcept { return static_cast<double>(t) * msPerTick; };
            const auto loadMs = [&](const auto& a) noexcept {
                return static_cast<double>(a.load(std::memory_order_relaxed)) * msPerTick;
            };
            const auto bytesMb = [](const auto& a) noexcept {
                return static_cast<double>(a.load(std::memory_order_relaxed)) / (1024.0 * 1024.0);
            };

            const auto& phase = GetPhaseProfileCounters();
            const auto& fenceProf = pc_compat::GetScarlettFenceWaitProfile();

            FrameSeriesSnapshot& allSnap = allSnapScratch_;
            FrameSeriesSnapshot& s3dSnap = s3dSnapScratch_;
            bool directPresent = false;
            UINT64 snapConsecutive3dIntervals = 0ull;
            double snapNon3dGapTotalMs = 0.0;
            double snapNon3dGapMaxMs = 0.0;
            UINT64 snapNon3dGapFrames = 0ull;

            auto copySeries = [](const FrameTimingSeries& src, FrameSeriesSnapshot& dst) {
                dst.samples.resize(src.filledCount);
                if (src.filledCount > 0u) {
                    std::memcpy(dst.samples.data(), src.dtSamples.data(), src.filledCount * sizeof(float));
                }
                static_cast<FrameSeriesTotals&>(dst) = static_cast<const FrameSeriesTotals&>(src);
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
            const UINT64 latestFc = latestFrameCounter_.load(std::memory_order_relaxed);
            const UINT64 latestS3dPres = latestScene3dPresented_.load(std::memory_order_relaxed);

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
                static_cast<unsigned long>(GetCurrentProcessId()), elapsedSec,
                isExit ? "exit" : "periodic", pc_compat::TraceEnabled() ? 1u : 0u,
                IsPhaseProfileEnabledFast() ? 1u : 0u,
                directPresent ? "present_x" : "close_frame_counter", ull(flushes)));

            AppendQuadMaskAudit(line, appendFmt);

            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][phase_profile] closes=%llu refresh=%.2fms nativeClose=%.2fms "
                "computeDispatches=%llu compute=%.2fms\n",
                loadUll(phase.closeCount), loadMs(phase.closeRefreshTicks), loadMs(phase.closeNativeTicks),
                loadUll(phase.computeDispatchCount), loadMs(phase.computeDispatchTicks)));
            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][compute_subphase] udResolve=%.2fms tblUma=%.2fms matDirty=%.2fms "
                "bindlessUma=%.2fms uavShadow=%.2fms uavRb=%.2fms nativeRec=%.2fms fallback=%.2fms slotMem=%.2fms\n",
                loadMs(phase.computeSubUdResolveTicks), loadMs(phase.computeSubTblUmaTicks),
                loadMs(phase.computeSubMatDirtyTicks), loadMs(phase.computeSubBindlessUmaTicks),
                loadMs(phase.computeSubUavShadowTicks), loadMs(phase.computeSubUavReadbackTicks),
                loadMs(phase.computeSubNativeRecTicks), loadMs(phase.computeSubFallbackTicks),
                loadMs(phase.computeSubSlotMemoryTicks)));
            {
                char uavProfile[kSelectiveUavReadbackProfileTextCapacity]{};
                const int n = FormatSelectiveUavReadbackProfile(uavProfile, sizeof(uavProfile), msPerTick);
                if (n > 0 && static_cast<size_t>(n) < sizeof(uavProfile)) {
                    out.append(uavProfile, static_cast<size_t>(n));
                } else if (n > 0) {
                    appendFmt(std::snprintf(
                        line, sizeof(line),
                        "[pc_compat][uav_rb_prof_status] status=truncated required_chars=%d buffer_bytes=%zu\n",
                        n, sizeof(uavProfile)));
                } else {
                    out.append("[pc_compat][uav_rb_prof_status] status=format_error\n");
                }
            }
            if (FormatTableUmaProfile(line, sizeof(line), msPerTick)) {
                appendFmt(static_cast<int>(std::strlen(line)));
            }
            if (const auto pageDir = pc_compat::ScarlettTranslatedPageDirectory::GetPrimaryInstance()) {
                const auto sm = pageDir->SnapshotStats();
                appendFmt(std::snprintf(
                    line, sizeof(line),
                    "[pc_compat][slot_memory_telemetry] init=%u ready=%u cpuFault=%u synced=%u "
                    "copies=%u active=%u titleBufs=%u arenas=%u pages=%u arenaPages=%u heaps=%u "
                    "faultsDrained=%llu faultPages=%llu dirSyncs=%llu dirChunks=%llu "
                    "arenaUploads=%llu dwordsMerged=%llu openedWr=%llu unreg=%llu bvhReady=%u pendingFaults=%u residentFaultArena=%u faultRefresh=%llu faultRetry=%llu arenaRead4k=%llu arenaSkip4k=%llu arenaReadFail=%llu retrySuppressed=%llu submitRefresh=%llu submitRefreshFail=%llu arenaMirrorReservedBytes=%llu arenaMirrorCommittedBytes=%llu arenaGpuBytes=%llu arenaRetiredGpuBytes=%llu uploadSnapshotDecommittedBytes=%llu fastHeap=%u/%u fastHeapDrop=%llu heapFastMiss=%llu\n",
                    sm.initialized ? 1u : 0u, sm.runtimeWiringReady ? 1u : 0u,
                    sm.faultBufferCpuMapped ? 1u : 0u, sm.gpuDirectorySynced ? 1u : 0u,
                    sm.copyCount, sm.activeCopyCount, sm.titleBufferCopyCount, sm.arenaCount,
                    sm.populatedPageCount, sm.arenaPageCount, sm.boundHeapCount,
                    ull(sm.faultsDrained), ull(sm.faultPagesMapped), ull(sm.directorySyncs),
                    ull(sm.directoryChunksUploaded), ull(sm.arenaPageUploads), ull(sm.arenaDwordsMerged),
                    ull(sm.titleBuffersOpenedForWrite), ull(sm.titleBuffersUnregistered),
                    pageDir->HasCompletedBvhBuild() ? 1u : 0u, sm.pendingFaultPages, sm.residentFaultArenaPages,
                    ull(sm.faultArenaRefreshes), ull(sm.faultRetries), ull(sm.arenaRefreshPiecesRead),
                    ull(sm.arenaRefreshPiecesSkipped), ull(sm.arenaRefreshReadFailures), ull(sm.arenaReadRetrySuppressed),
                    ull(sm.arenaSubmitRefreshPages), ull(sm.arenaSubmitRefreshFailures),
                    ull(sm.arenaMirrorReservedBytes), ull(sm.arenaMirrorCommittedBytes),
                    ull(sm.arenaGpuBytes), ull(sm.arenaRetiredGpuBytes), ull(sm.uploadSnapshotDecommittedBytes),
                    sm.fastHeapCacheCount, sm.fastHeapCachePeakCount,
                    ull(sm.fastHeapCacheDropCount), ull(sm.heapFastMissCount)));
                appendFmt(std::snprintf(
                    line, sizeof(line),
                    "[pc_compat][arena_refresh_telemetry] initialSnapshots=%llu initialRead4k=%llu existingRead4k=%llu readCalls=%llu submitInitial=%llu submitExisting=%llu "
                    "journal(ok=%llu fail=%llu clean=%llu) submitJournal(ok=%llu fail=%llu clean=%llu) "
                    "guard(clean=%llu fastGen=%llu arm=%llu nonStream=%llu preArm=%llu fail=%llu) "
                    "recordingWindows(hit=%llu pagesAvoided=%llu lockFree=%llu) pools(rec=%llu/%llu stg=%llu/%llu) retrySuppressed=%llu submitRetrySuppressed=%llu coalescedReads=%llu invalidId=%llu retryExhaust=%llu us(lock=%llu id=%llu arm=%llu read=%llu evict=%llu sync=%llu) evictPages=%llu evictTier3=%llu evictTier4=%llu evictDrains=%llu\n",
                    ull(sm.arenaInitialSnapshotPages), ull(sm.arenaRefreshInitialPiecesRead),
                    ull(sm.arenaRefreshPiecesRead - sm.arenaRefreshInitialPiecesRead), ull(sm.arenaRefreshReadCalls),
                    ull(sm.arenaSubmitInitialRefreshPages), ull(sm.arenaSubmitRefreshPages - sm.arenaSubmitInitialRefreshPages),
                    ull(sm.arenaJournalQuerySuccesses), ull(sm.arenaJournalQueryFailures), ull(sm.arenaJournalCleanPages),
                    ull(sm.arenaSubmitJournalQuerySuccesses), ull(sm.arenaSubmitJournalQueryFailures), ull(sm.arenaSubmitJournalCleanPages),
                    ull(sm.arenaGuardCleanSkips), ull(sm.arenaGuardFastGenSkips), ull(sm.arenaGuardArms),
                    ull(sm.arenaGuardNonStreamArms), ull(sm.arenaGuardPreArms), ull(sm.arenaGuardArmFailures),
                    ull(sm.arenaRecordingWindowHits), ull(sm.arenaRecordingWindowPagesAvoided), ull(sm.arenaLockFreeWindowHits),
                    ull(sm.uploadRecorderPoolHits), ull(sm.uploadRecorderPoolMisses),
                    ull(sm.uploadStagingPoolHits), ull(sm.uploadStagingPoolMisses),
                    ull(sm.arenaJournalRetrySuppressed), ull(sm.arenaSubmitJournalRetrySuppressed),
                    ull(sm.arenaReadCallsCoalesced), ull(sm.arenaInvalidIdentitySkips), ull(sm.arenaSubmitRetryExhaustions),
                    ull(sm.arenaLockWaitUs), ull(sm.arenaIdentityQueryUs), ull(sm.arenaGuardArmUs),
                    ull(sm.arenaReadMergeUs), ull(sm.arenaEvictUs), ull(sm.arenaSyncRecordUs),
                    ull(sm.arenaEvictPages), ull(sm.arenaEvictTier3), ull(sm.arenaEvictTier4), ull(sm.arenaEvictDrains)));
            }
            {
                const auto db = pc_compat::ScarlettDepthPlaneBlitPass::SnapshotGlobalTelemetry();
                appendFmt(std::snprintf(
                    line, sizeof(line),
                    "[pc_compat][uav_depth_twin_telemetry] depthBlits=%llu singlePlane=%llu stencil=%llu fail=%llu\n",
                    ull(db.depthBlits), ull(db.singlePlaneCopies), ull(db.stencilCopies), ull(db.blitFailures)));
            }
            {
                const auto hwrt = pc_compat::hwrt::SnapshotHwRtTelemetry();
                appendFmt(std::snprintf(
                    line, sizeof(line),
                    "[pc_compat][hwrt_telemetry] active=%u initOk=%u initFails=%llu "
                    "blasBuilds=%llu blasRefits=%llu tlasBuilds=%llu rehydrates=%llu copies=%llu "
                    "bindHits=%llu bindDummyFallback=%llu bindFails=%llu "
                    "blasGeoms=%llu blasSkip=%llu blasEmpty=%llu fixupRollbacks=%llu "
                    "remapDrops=%llu slab=%llu\n",
                    hwrt.active ? 1u : 0u, hwrt.initOk ? 1u : 0u, ull(hwrt.initFails),
                    ull(hwrt.blasBuilds), ull(hwrt.blasRefits), ull(hwrt.tlasBuilds),
                    ull(hwrt.rehydrates), ull(hwrt.copies),
                    ull(hwrt.bindHits), ull(hwrt.bindDummyFallback), ull(hwrt.bindFails),
                    ull(hwrt.blasGeomsBuilt), ull(hwrt.blasGeomsSkipped), ull(hwrt.blasEmptySkipped),
                    ull(hwrt.blasFixupRollbacks), ull(hwrt.tlasRemapTableDrops), ull(hwrt.slabResolved)));
                const auto& memory = hwrt.memory;
                if (memory.enabled) {
                    appendFmt(std::snprintf(
                        line, sizeof(line),
                        "[pc_compat][hwrt_memory] trackingFailures=%llu ownersSampled=%u "
                        "activeAsEntries=%llu retiredAsEntries=%llu pinnedBlasVectorBytes=%llu "
                        "blas(liveCount=%llu liveBytes=%llu allocatedBytes=%llu releasedBytes=%llu) "
                        "tlas(liveCount=%llu liveBytes=%llu allocatedBytes=%llu releasedBytes=%llu) "
                        "scratch(liveCount=%llu liveBytes=%llu allocatedBytes=%llu releasedBytes=%llu) "
                        "upload(liveCount=%llu liveBytes=%llu allocatedBytes=%llu releasedBytes=%llu)\n",
                        ull(memory.trackingFailures), memory.ownersSampled ? 1u : 0u,
                        ull(memory.activeAsEntries), ull(memory.retiredAsEntries), ull(memory.pinnedBlasVectorBytes),
                        ull(memory.blas.liveCount), ull(memory.blas.liveBytes),
                        ull(memory.blas.allocatedBytes), ull(memory.blas.releasedBytes),
                        ull(memory.tlas.liveCount), ull(memory.tlas.liveBytes),
                        ull(memory.tlas.allocatedBytes), ull(memory.tlas.releasedBytes),
                        ull(memory.scratch.liveCount), ull(memory.scratch.liveBytes),
                        ull(memory.scratch.allocatedBytes), ull(memory.scratch.releasedBytes),
                        ull(memory.upload.liveCount), ull(memory.upload.liveBytes),
                        ull(memory.upload.allocatedBytes), ull(memory.upload.releasedBytes)));
                }
            }
            appendFmt(pc_compat::FormatIndirectMemoryTelemetry(line, sizeof(line)));
            {
                char queryPredLine[1024]{};
                if (FormatQueryPredicationTelemetry(queryPredLine, sizeof(queryPredLine))) {
                    out.append(queryPredLine);
                    out.push_back('\n');
                }
            }

            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][phase_profile_ext] cbvStage=%llu(%.2fms) srvWrite=%llu(%.2fms) "
                "srvDedup=%llu copyDesc=%llu(%.2fms) execLists=%llu(%.2fms) fenceWait=%llu/%llu(%.2fms)\n",
                loadUll(phase.cbvStageCount), loadMs(phase.cbvStageTicks),
                loadUll(phase.srvWriteCount), loadMs(phase.srvWriteTicks),
                ull(GetSrvWriteDedupHits()),
                loadUll(phase.copyDescCount), loadMs(phase.copyDescTicks),
                loadUll(phase.execListsCount), loadMs(phase.execListsTicks),
                loadUll(fenceProf.callCount), loadUll(fenceProf.nullEventCount), loadMs(fenceProf.ticks)));

            AppendFramewaitsTelemetryLine(out);

            const auto rawDescWork = pc_compat::descriptor_bridge_detail::GetRawDescriptorWork();
            appendFmt(std::snprintf(line, sizeof(line),
                "[pc_compat][raw_descriptor_work] srvStaged=%llu srvStageDedup=%llu srvSameBytesMiss=%llu "
                "srvHistoryReuse=%llu srvHistoryNew=%llu matHistoryHit=%llu matDecode=%llu matVisit=%llu\n",
                ull(rawDescWork[0]), ull(rawDescWork[1]), ull(rawDescWork[2]), ull(rawDescWork[3]),
                ull(rawDescWork[4]), ull(rawDescWork[5]), ull(rawDescWork[6]), ull(rawDescWork[7])));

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
                        ull(a.conventionalBytes), ull(a.physicalBytes), ull(a.virtualBytes),
                        ull(a.gpuOptimalBytes), ull(a.sectionCount), ull(a.sectionBytes),
                        ull(a.sectionCommittedBytes), ull(a.demandSectionBytes), ull(a.demandCommittedBytes)));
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
                    ull(allocStats.createdCount), ull(allocStats.totalResets), ull(allocStats.rebuildCount),
                    ull(allocStats.rebuildFailures), ull(allocStats.deferredFenceSkips),
                    ull(allocStats.deferredOpenClosed), static_cast<unsigned>(allocStats.maxResetCount),
                    static_cast<unsigned>(allocStats.threshold), ull(allocStats.reclaimedLists),
                    ull(allocStats.reclaimedLeases), loadUll(g_openListOptTelemetry.keptOpen),
                    loadUll(g_openListOptTelemetry.resetSkips), loadUll(g_openListOptTelemetry.closedByMismatch),
                    loadUll(g_openListOptTelemetry.closedByExec), loadUll(g_openListOptTelemetry.closedByDestroy)));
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
                    "[pc_compat][compute_prewarm] queued=%llu outstanding=%llu ready=%llu failed=%llu cancelled=%llu prefetched=%llu adopted=%llu cached=%llu compiled=%llu\n",
                    ull(prewarm.queued), ull(prewarm.outstanding), ull(prewarm.ready), ull(prewarm.failed),
                    ull(prewarm.cancelled), ull(prewarm.prefetched), ull(prewarm.adopted),
                    ull(prewarm.cached), ull(prewarm.compiled)));
                const auto gfxPrewarm = pc_compat::translated_gfx::SnapshotGraphicsPrewarmProgress();
                appendFmt(std::snprintf(line, sizeof(line),
                    "[pc_compat][graphics_prewarm] queued=%llu outstanding=%llu ready=%llu failed=%llu stale=%llu cancelled=%llu cached=%llu compiled=%llu\n",
                    ull(gfxPrewarm.queued), ull(gfxPrewarm.outstanding), ull(gfxPrewarm.ready),
                    ull(gfxPrewarm.failed), ull(gfxPrewarm.stale), ull(gfxPrewarm.cancelled),
                    ull(gfxPrewarm.cached), ull(gfxPrewarm.compiled)));
                const auto menuPrewarm = pc_compat::translated_shader_cache::MenuPrewarmCoordinator::Global().Snapshot();
                appendFmt(std::snprintf(line, sizeof(line),
                    "[pc_compat][menu_prewarm] state=%s reason=%s hold=%u csDone=%llu csTotal=%llu "
                    "gfxDone=%llu gfxTotal=%llu cached=%llu compiled=%llu failed=%llu stale=%llu elapsedMs=%llu\n",
                    pc_compat::translated_shader_cache::MenuPrewarmStateName(menuPrewarm.state),
                    pc_compat::translated_shader_cache::MenuPrewarmReleaseReasonName(menuPrewarm.releaseReason),
                    menuPrewarm.holdingInput ? 1u : 0u,
                    ull(menuPrewarm.computeCompleted), ull(menuPrewarm.computeQueued),
                    ull(menuPrewarm.graphicsCompleted), ull(menuPrewarm.graphicsQueued),
                    ull(menuPrewarm.cachedCount), ull(menuPrewarm.compiledCount),
                    ull(menuPrewarm.failedCount), ull(menuPrewarm.staleCount),
                    ull(menuPrewarm.elapsedMs)));
                pc_compat::translated_shader_cache::PipelineLibraryTelemetry libTel{};
                pc_compat::translated_shader_cache::PsoWorkerPoolTelemetry poolTel{};
                if (pc_compat::translated_shader_cache::SnapshotPrimaryPsoTelemetry(libTel, poolTel)) {
                    const auto internTel =
                        pc_compat::translated_shader_cache::SnapshotTranslationCacheTelemetry();
                    appendFmt(std::snprintf(line, sizeof(line),
                        "[pc_compat][pso_pipeline_telemetry] warm=%u serving=%u shards=%u "
                        "workers(cache=%u cold=%u screen=%u) queues(cache=%u cold=%u screen=%u) "
                        "mem(lim=%u commit=%u mod=%u) slowThr=%u boost=%llu defer=%llu "
                        "hits(load=%llu dedup=%llu store=%llu miss=%llu coalesced=%llu) dedupActive=%llu "
                        "intern(rsHit=%llu rsMiss=%llu rsEnt=%llu) "
                        "stageUs(queue=%llu/%llu/%llu prep=%llu/%llu/%llu cache=%llu/%llu/%llu cold=%llu/%llu/%llu memThr=%llu/%llu/%llu)\n",
                        libTel.warmOnDisk ? 1u : 0u, libTel.warmCacheServing ? 1u : 0u, libTel.materializedLibraryShardCount,
                        poolTel.cacheLoadWorkers, poolTel.coldCompileWorkers, poolTel.screenWorkers,
                        poolTel.cacheQueueDepth, poolTel.coldQueueDepth, poolTel.screenQueueDepth,
                        poolTel.limitedHostRam ? 1u : 0u, poolTel.commitPressure ? 1u : 0u,
                        poolTel.moderateMemoryPressure ? 1u : 0u, poolTel.slowThrottleActive ? 1u : 0u,
                        ull(poolTel.priorityBoostCount), ull(poolTel.memoryDeferRetryCount),
                        ull(libTel.loadedCount), ull(libTel.lazyDedupHitCount), ull(libTel.storedCount),
                        ull(libTel.compileMissCount), ull(libTel.inFlightCoalescedCount), ull(libTel.activeDedupEntries),
                        ull(internTel.rootSigInternHits), ull(internTel.rootSigInternMisses), ull(internTel.rootSigInternEntries),
                        ull(libTel.queueWait.count), ull(libTel.queueWait.totalUs), ull(libTel.queueWait.maxUs),
                        ull(libTel.prepare.count), ull(libTel.prepare.totalUs), ull(libTel.prepare.maxUs),
                        ull(libTel.cacheLoad.count), ull(libTel.cacheLoad.totalUs), ull(libTel.cacheLoad.maxUs),
                        ull(libTel.coldCompile.count), ull(libTel.coldCompile.totalUs), ull(libTel.coldCompile.maxUs),
                        ull(libTel.memoryThrottle.count), ull(libTel.memoryThrottle.totalUs), ull(libTel.memoryThrottle.maxUs)));
                }
                UINT64 gfxIdx = 0ull, gfxInst = 0ull, gfxMesh = 0ull, gfxNoOv = 0ull;
                pc_compat::translated_gfx::TranslatedGraphicsSkipBreakdown gfxBk{};
                GetTranslatedGraphicsTelemetryWithSkipBreakdown(gfxIdx, gfxInst, gfxMesh, gfxNoOv, gfxBk);
                const UINT64 gfxSkip = gfxBk.Total();
                UINT64 indDraw = 0ull, indIdx = 0ull, indDisp = 0ull, indMesh = 0ull, indSkip = 0ull;
                GetTranslatedIndirectTelemetrySnapshot(indDraw, indIdx, indDisp, indMesh, indSkip);
                appendFmt(std::snprintf(line, sizeof(line),
                    "[pc_compat][translated_pack_telemetry] %s csRecorded=%llu csSkipped=%llu "
                    "csSkip(heap=%llu ud=%llu[c=%llu tu=%llu tr=%llu th=%llu tl=%llu] rd=%llu va=%llu str=%llu al=%llu) "
                    "slotMemorySkip(direct=%llu indirect=%llu) "
                    "gfxIdx=%llu gfxInst=%llu gfxMesh=%llu gfxSkip=%llu gfxNoOv=%llu "
                    "indDraw=%llu indIdx=%llu indDisp=%llu indMesh=%llu indSkip=%llu\n",
                    stats.data(),
                    loadUll(translated.recorded), loadUll(translated.skipped), loadUll(translated.skipHeap),
                    loadUll(translated.skipUserData), loadUll(translated.skipUdConst),
                    loadUll(translated.skipUdTableUnbound), loadUll(translated.skipUdTableResolve),
                    loadUll(translated.skipUdTableHeapBound), loadUll(translated.skipUdTableLimit),
                    loadUll(translated.skipRootDesc), loadUll(translated.skipRootVa),
                    loadUll(translated.skipStride), loadUll(translated.skipAlias),
                    loadUll(translated.skipSlotMemoryDirect), loadUll(translated.skipSlotMemoryIndirect),
                    ull(gfxIdx), ull(gfxInst), ull(gfxMesh), ull(gfxSkip), ull(gfxNoOv),
                    ull(indDraw), ull(indIdx), ull(indDisp), ull(indMesh), ull(indSkip)));
                appendFmt(std::snprintf(line, sizeof(line),
                    "[pc_compat][recording_workload] gfxAttempts=%llu csAttempts=%llu indirectAttempts=%llu "
                    "nativeGfxDirect=%llu nativeCsTotal=%llu nativeGfxIndirectChunks=%llu nativeCsIndirectChunks=%llu\n",
                    loadUll(phase.graphicsRecordingAttempts), loadUll(phase.computeRecordingAttempts),
                    loadUll(phase.indirectRecordingAttempts), ull(gfxIdx + gfxInst + gfxMesh),
                    loadUll(pc_compat::scarlett_compute::GetComputeDispatchCounters().nativeDispatches),
                    ull(GetNativeGraphicsIndirectChunkCount()), loadUll(phase.indirectComputeChunks)));
                appendFmt(std::snprintf(line, sizeof(line),
                    "[pc_compat][uma_copy_sync] bufCpu=%llu bufGpu=%llu bufMirror=%llu "
                    "texCpu=%llu texGpu=%llu texSub=%llu cpuMB=%.2f slabs(gpu=%llu std=%llu) "
                    "barStagedMB=%.2f systemStagedMB=%.2f "
                    "bufRej(prx=%llu gwr=%llu dsc=%llu bnd=%llu acc=%llu stg=%llu) "
                    "texRej(prx=%llu gwr=%llu dsc=%llu bnd=%llu acc=%llu stg=%llu)\n",
                    loadUll(g_umaCopySyncTelemetry.bufCpuSrc), loadUll(g_umaCopySyncTelemetry.bufGpuSrc),
                    loadUll(g_umaCopySyncTelemetry.bufDstMirror), loadUll(g_umaCopySyncTelemetry.texCpuSrc),
                    loadUll(g_umaCopySyncTelemetry.texGpuSrc), loadUll(g_umaCopySyncTelemetry.texSubSrc),
                    bytesMb(g_umaCopySyncTelemetry.cpuBytes),
                    loadUll(g_umaCopySyncTelemetry.gpuUploadSlabs), loadUll(g_umaCopySyncTelemetry.stdUploadSlabs),
                    bytesMb(g_umaCopySyncTelemetry.barCopyBytes), bytesMb(g_umaCopySyncTelemetry.systemCopyBytes),
                    loadUll(g_umaCopySyncTelemetry.bufRejProxy), loadUll(g_umaCopySyncTelemetry.bufRejGpuWr),
                    loadUll(g_umaCopySyncTelemetry.bufRejDesc), loadUll(g_umaCopySyncTelemetry.bufRejCpuBnd),
                    loadUll(g_umaCopySyncTelemetry.bufRejCpuAcc), loadUll(g_umaCopySyncTelemetry.bufRejStage),
                    loadUll(g_umaCopySyncTelemetry.texPlacedRejProxy), loadUll(g_umaCopySyncTelemetry.texPlacedRejGpuWr),
                    loadUll(g_umaCopySyncTelemetry.texPlacedRejDesc), loadUll(g_umaCopySyncTelemetry.texPlacedRejCpuBnd),
                    loadUll(g_umaCopySyncTelemetry.texPlacedRejCpuAcc), loadUll(g_umaCopySyncTelemetry.texPlacedRejStage)));
                {
                    char bufRefLine[2048]{};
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
                UINT64 gfxTableOom = 0ull, gfxTableInv = 0ull;
                GetTranslatedGfxTableResolveErrorCounts(gfxTableOom, gfxTableInv);
                appendFmt(std::snprintf(line, sizeof(line),
                    "[pc_compat][translated_gfx_skip_breakdown] rec=%llu pend=%llu c=%llu h=%llu "
                    "pNo=%llu pRtv=%llu pDsv=%llu pStr=%llu pOth=%llu top=%llu ia=%llu "
                    "str=%llu life=%llu bInv=%llu bH=%llu bT=%llu bVa=%llu tOom=%llu tInv=%llu gfxStableXEpoch=%llu\n",
                    ull(gfxBk.recording), ull(gfxBk.pendingCustom), ull(gfxBk.constant), ull(gfxBk.heaps),
                    ull(gfxBk.providerNoPlan), ull(gfxBk.providerRtv), ull(gfxBk.providerDsv),
                    ull(gfxBk.providerStride), ull(gfxBk.providerOther), ull(gfxBk.topology),
                    ull(gfxBk.iaStage), ull(gfxBk.strides), ull(gfxBk.lifetime), ull(gfxBk.bridgeInvalid),
                    ull(gfxBk.bridgeHeap), ull(gfxBk.bridgeTable), ull(gfxBk.bridgeRootVa),
                    ull(gfxTableOom), ull(gfxTableInv), ull(GetGraphicsStableCrossEpochHits())));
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
                        "srvReuse(cand=%llu hit=%llu pCand=%llu pHit=%llu) "
                        "journal(mutGenReuse=%llu shardInvReuse=%llu fastNotBuf=%llu untouchedSkip=%llu bgTex=%llu tblAnom=%llu tblRebuild=%llu)\n",
                        ull(ms.tableSyncs), ull(ms.cbvMirrored), ull(ms.srvMirrored), ull(ms.uavMirrored),
                        ull(ms.lazyMirrored), ull(ms.nullSlots), ull(ms.bindlessPages), ull(ms.bindlessSlots),
                        ull(ms.writeWatchActive), ull(ms.resolveOom), ull(ms.resolveInv),
                        ull(ms.resolveDirectInPlace), ull(ms.resolveDynLease), ull(ms.poolPressureDrains),
                        ull(ms.srvTableReuseCandidates), ull(ms.srvTableReuseHits),
                        ull(ms.pendingSrvTableCandidates), ull(ms.pendingSrvTableReuseHits),
                        ull(ms.tableMutGenReuseHits), ull(ms.shardInvReuseHits),
                        ull(ms.fastNotBufferSkips), ull(ms.touchedHeapSyncSkips),
                        ull(ms.bgTexUpgradeDrains), ull(ms.drawTableSizeAnomalies),
                        ull(ms.drawTableMismatchRebuilds)));
                    if (IsPhaseProfileEnabledFast()) {
                        appendFmt(std::snprintf(line, sizeof(line),
                            "[pc_compat][ud_resolve_prof] setup=%.2fms sync=%.2fms(dir=%.2fms[pend=%.2fms defTex=%.2fms] cbv=%.2fms mat=%.2fms) copy=%.2fms popOther=%.2fms "
                            "cnt(copyRuns=%llu stripeLocks=%llu syncCalls=%llu[dir=%llu cbv=%llu mat=%llu])\n",
                            ticksMs(ms.profUdSetupTicks), ticksMs(ms.profUdSyncTicks),
                            ticksMs(ms.profUdSyncDirTicks), ticksMs(ms.profUdSyncPendTicks),
                            ticksMs(ms.profUdSyncDefTexTicks), ticksMs(ms.profUdSyncCbvTicks),
                            ticksMs(ms.profUdSyncMatTicks), ticksMs(ms.profUdCopyTicks),
                            ticksMs(ms.profUdPopOtherTicks), ull(ms.profUdCopyRuns), ull(ms.profUdStripeLocks),
                            ull(ms.profUdSyncCalls), ull(ms.profUdSyncDirCalls),
                            ull(ms.profUdSyncCbvCalls), ull(ms.profUdSyncMatCalls)));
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
                            ull(entry.heapId), static_cast<UINT>(entry.type), entry.baseSlot, pool.capacity,
                            pool.usedSlots, pool.peakUsedSlots, pool.freeSlots, pool.minFreeSlots,
                            pool.largestFreeRun, pool.freeRunCount, pool.liveLeaseCount, pool.peakLiveLeaseCount,
                            ull(pool.totalAllocCount), ull(pool.totalReleaseCount), ull(pool.highEndAllocCount),
                            ull(pool.lowEndAllocCount), ull(pool.pressureDrainCalls), ull(pool.pressureDrainSucceeded),
                            ull(pool.pressureDrainFailed), ull(pool.activeShareHits)));
                        appendFmt(std::snprintf(line, sizeof(line),
                            "[pc_compat][descriptor_pool_diag] heapId=%llu "
                            "peakBuckets(1=%u/%u 2-16=%u/%u 17-64=%u/%u 65-128=%u/%u 129-256=%u/%u >256=%u/%u) "
                            "share(liveRec=%llu epRej=%llu prefShort=%llu cbvVaDiff=%llu evict=%llu/%llu "
                            "unshare[half=%llu nonTok=%llu cbvLim=%llu cbvFail=%llu ep=%llu]) "
                            "epochs(dir=%llu inv=%llu rec=%llu tex=%llu top=%llu)\n",
                            ull(entry.heapId),
                            pool.peakBucketLeases[0], pool.peakBucketSlots[0],
                            pool.peakBucketLeases[1], pool.peakBucketSlots[1],
                            pool.peakBucketLeases[2], pool.peakBucketSlots[2],
                            pool.peakBucketLeases[3], pool.peakBucketSlots[3],
                            pool.peakBucketLeases[4], pool.peakBucketSlots[4],
                            pool.peakBucketLeases[5], pool.peakBucketSlots[5],
                            ull(pool.shareLiveRecHits), ull(pool.shareEpochReject), ull(pool.sharePrefixShort),
                            ull(pool.shareKeyDiffCbvOnly), ull(pool.shareSrcEvicts), ull(pool.shareContentEvicts),
                            ull(pool.shareNotShareHalf), ull(pool.shareNotShareNonTok), ull(pool.shareNotShareCbvLim),
                            ull(pool.shareNotShareCbvFail), ull(pool.shareNotShareEpoch),
                            ull(epochs.directMirror), ull(epochs.vaInvalidation), ull(epochs.recordEvict),
                            ull(epochs.deferredTexEvict), ull(epochs.vaTopology)));
                    }
                    appendFmt(std::snprintf(line, sizeof(line),
                        "[pc_compat][srv_table_reuse] candidates=%llu hits=%llu pendingCandidates=%llu pendingHits=%llu\n",
                        ull(ms.srvTableReuseCandidates), ull(ms.srvTableReuseHits),
                        ull(ms.pendingSrvTableCandidates), ull(ms.pendingSrvTableReuseHits)));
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
                ull(allSnap.totalFrames), ull(allSnap.totalSamples),
                allStats.medianMs, allStats.p95Ms, allStats.p99Ms, allStats.avgMs, allStats.minMs, allStats.maxMs,
                allStats.fpsMedian, allStats.fpsAvg, allStats.presAvgMs, allStats.reclaimAvgMs));

            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][frame_stats_3d] frames=%llu samples=%llu dt_median_ms=%.2f dt_p95_ms=%.2f "
                "dt_p99_ms=%.2f dt_avg_ms=%.2f dt_min_ms=%.2f dt_max_ms=%.2f fps_median=%.1f fps_avg=%.1f "
                "gb_draws_total=%llu gb_draws_max=%llu pres_avg_ms=%.2f reclaim_avg_ms=%.2f\n",
                ull(s3dSnap.totalFrames), ull(s3dSnap.totalSamples),
                s3dStats.medianMs, s3dStats.p95Ms, s3dStats.p99Ms, s3dStats.avgMs, s3dStats.minMs, s3dStats.maxMs,
                s3dStats.fpsMedian, s3dStats.fpsAvg, ull(s3dSnap.gbDrawsTotal), ull(s3dSnap.gbDrawsMax),
                s3dStats.presAvgMs, s3dStats.reclaimAvgMs));

            const auto& presProf = pc_compat::GetScarlettPresentTimingProfile();
            const UINT64 pres3dCount = presProf.pres3dCount.load(std::memory_order_relaxed);
            const UINT64 presUiCount = presProf.presUiCount.load(std::memory_order_relaxed);
            const auto avgTicksMs = [&](const auto& sumTicks, UINT64 count) noexcept {
                return (count > 0ull) ? (loadMs(sumTicks) / static_cast<double>(count)) : 0.0;
            };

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
            const UINT64 gpuSamples3d = gpuUtil.frameSamples3d;
            // Duration sums are stored in nanoseconds (converted at record time).
            const double gpuCopyAvgMs = (gpuSamples3d > 0ull)
                ? (static_cast<double>(gpuProf.presentCopyNsSum3d.load(std::memory_order_relaxed)) /
                   static_cast<double>(gpuSamples3d) / 1000000.0)
                : 0.0;
            const UINT64 rbSamples = gpuProf.readbackSamples.load(std::memory_order_relaxed);
            const double gpuReadbackAvgMs = (rbSamples > 0ull)
                ? (static_cast<double>(gpuProf.readbackDeltaNsSum.load(std::memory_order_relaxed)) /
                   static_cast<double>(rbSamples) / 1000000.0)
                : 0.0;

            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][frame_stats_3d_wait] frames_3d=%llu pres_wait_median_ms=%.2f pres_wait_avg_ms=%.2f "
                "pres_wait_max_ms=%.2f pres_wait_blocked=%llu pres_call_avg_ms=%.2f pres_call_max_ms=%.2f "
                "pres_ui_wait_avg_ms=%.2f pres_ui_call_avg_ms=%.2f non_3d_gap_ms=%.2f non_3d_gap_max_ms=%.2f "
                "non_3d_gap_frames=%llu gpu_frame_avg_ms=%.2f gpu_frame_max_ms=%.2f gpu_copy_avg_ms=%.2f "
                "gpu_ts_samples=%llu gpu_readback_avg_ms=%.2f gpu_readback_samples=%llu "
                "gpu_active_avg_ms=%.2f gpu_busy_pct=%.1f\n",
                ull(pres3dCount), pres3dWaitMedianMs, avgTicksMs(presProf.pres3dWaitTicksSum, pres3dCount),
                loadMs(presProf.pres3dWaitTicksMax), loadUll(presProf.pres3dWaitBlockedCount),
                avgTicksMs(presProf.pres3dCallTicksSum, pres3dCount), loadMs(presProf.pres3dCallTicksMax),
                avgTicksMs(presProf.presUiWaitTicksSum, presUiCount), avgTicksMs(presProf.presUiCallTicksSum, presUiCount),
                non3dGapAvgMs, snapNon3dGapMaxMs, ull(snapNon3dGapFrames),
                gpuUtil.frameSpanMs, gpuUtil.frameSpanMaxMs, gpuCopyAvgMs, ull(gpuSamples3d),
                gpuReadbackAvgMs, ull(rbSamples), gpuUtil.activeGpuMs, gpuUtil.gpuBusyPct));

            AppendFrameExecutionSamples(out);
            const auto rbStats = pc_compat::SnapshotPlacedBufferReadbackStats();
            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][cmdlist_counters] closes=%llu close_fail=%llu rec_fail=%llu clear_rtv=%llu "
                "clear_dsv=%llu barriers=%llu copy_mem=%llu frame_markers=%llu completions=%llu timestamps=%llu "
                "rb_q=%llu rb_pub=%llu rb_drop=%llu rb_fail=%llu rb_big=%llu rb_bytes=%llu "
                "copy_mem_native=%llu copy_mem_native_bytes=%llu "
                "deferred_values=%llu/%llu/%llu/%llu/%llu/%llu/%llu\n",
                ull(SumCounter(&CounterStripe::closes)), ull(SumCounter(&CounterStripe::closeFailures)),
                ull(SumCounter(&CounterStripe::recordingFailures)), ull(SumCounter(&CounterStripe::clearRtvs)),
                ull(SumCounter(&CounterStripe::clearDsvs)), ull(SumCounter(&CounterStripe::barriers)),
                ull(SumCounter(&CounterStripe::copyMem)), ull(SumCounter(&CounterStripe::frameMarkers)),
                ull(SumCounter(&CounterStripe::completions)), ull(SumCounter(&CounterStripe::timestamps)),
                ull(rbStats.queued), ull(rbStats.published), ull(rbStats.droppedRemap),
                ull(rbStats.failed), ull(rbStats.rejectedTooLarge), ull(rbStats.publishedBytes),
                ull(SumCounter(&CounterStripe::importedCopies)), ull(SumCounter(&CounterStripe::importedCopyBytes)),
                ull(SumDeferredReason(1u)), ull(SumDeferredReason(2u)), ull(SumDeferredReason(3u)),
                ull(SumDeferredReason(4u)), ull(SumDeferredReason(5u)), ull(SumDeferredReason(6u)),
                ull(SumDeferredReason(7u))));

            const UINT64 firstFailure = firstRecordingFailure_.load(std::memory_order_relaxed);
            if (firstFailure) {
                appendFmt(std::snprintf(line, sizeof(line),
                    "[pc_compat][cmdlist_first_failure] slot=0x%X hr=0x%08lX\n",
                    static_cast<UINT>(firstFailure >> 32), static_cast<DWORD>(firstFailure)));
            }

            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][scene3d_counters] frame_counter=%llu scene3d_presented=%llu\n",
                ull(latestFc), ull(latestS3dPres)));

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

    UINT64 SumDeferredReason(size_t reason) const noexcept
    {
        UINT64 total = 0ull;
        if (reason >= 8u) return total;
        for (const auto& stripe : stripes_) {
            total += stripe.deferredByReason[reason].load(std::memory_order_relaxed);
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
    static shutdown_detail::ProcessTerminationStorage<InProcessTelemetryCollector> s_collector(
        g_telemetryProcessTerminating, []() noexcept {
            // Keep the cached path alive through ordinary collector cleanup.
            static_cast<void>(GetTelemetryFilePathCachedRef());
            return InProcessTelemetryCollector{};
        });
    static const bool s_atexitArmed = []() noexcept {
        std::atexit([]() noexcept {
            // On true process exit the loader has stopped peer threads. Do
            // not snapshot providers, query configuration, write or join here.
            // Leave the last successfully published normal sample intact.
            shutdown_detail::RunAutomaticTelemetryShutdownIfLive(
                g_telemetryProcessTerminating, []() noexcept { s_collector.Get().Flush(true); });
        });
        return true;
    }();
    (void)s_atexitArmed;
    return s_collector.Get();
}

bool ShouldCollectTelemetryFileSamples() noexcept
{
    static const bool s_collect = !GetTelemetryFilePathCachedRef().empty();
    return s_collect;
}

template <void (InProcessTelemetryCollector::*Increment)() noexcept>
void IncrementTelemetryFileCounter() noexcept
{
    if (ShouldCollectTelemetryFileSamples()) {
        (GetTelemetryCollector().*Increment)();
    }
}

} // namespace

namespace cmdlist_telemetry {

// Suppress hot-path OutputDebugStringA whenever PC_COMPAT_TRACE=0 or
// PC_COMPAT_TELEMETRY_FILE is enabled (in-process low-overhead telemetry mode).
bool ShouldEmitHotDebugTrace() noexcept
{
    return pc_compat::TraceEnabled() && !TelemetryFileEnabled();
}

void RecordQuadSampleMaskDraw(const ScarlettCommandList& list,
    const translated_shader_cache::TranslatedGraphicsPlan& plan,
    ID3D12PipelineState* pipeline, TranslatedGraphicsOperation operation, bool indirect,
    void* caller) noexcept
{
    const auto& config = GetQuadMaskAuditConfig();
    if (!config.enabled || !caller) return;
    const auto image = runtime_context::TitleImageRange();
    const auto address = reinterpret_cast<uintptr_t>(caller);
    if (!image.Contains(address)) return;
    const auto callerRva = address - image.base;
    if (config.callerRva && config.callerRva != callerRva) return;

    auto& totals = g_quadMaskTotals[indirect ? 1u : 0u];
    totals.recorded.fetch_add(1u, std::memory_order_relaxed);
    if (!list.quadSampleMask) return;
    totals.overrides.fetch_add(1u, std::memory_order_relaxed);

    const UINT64 mask = *list.quadSampleMask;
    const UINT activeSamples = (1u << (std::min)(plan.sampleCount, 16u)) - 1u;
    std::array<UINT, 4> fields{};
    for (UINT i = 0u; i < fields.size(); ++i) {
        fields[i] = static_cast<UINT>(mask >> (16u * i)) & 0xffffu;
    }
    const UINT first = fields[0] & activeSamples;
    if (std::all_of(fields.begin() + 1, fields.end(), [first, activeSamples](UINT field) {
            return (field & activeSamples) == first;
        })) return;
    totals.mixed.fetch_add(1u, std::memory_order_relaxed);

    const QuadMaskDrawKey key{callerRva, list.graphicsPipelineIdentity, pipeline, mask, operation, indirect};
    thread_local QuadMaskDrawKey lastSample{};
    if (lastSample == key ||
        g_quadMaskSampleCount.load(std::memory_order_relaxed) >= g_quadMaskSamples.size()) return;

    // Recording workers never wait for telemetry. Keep one row per distinct
    // draw state and repeat the search on the next draw if the lock is busy.
    const std::unique_lock lock(g_quadMaskLock, std::try_to_lock);
    if (!lock.owns_lock()) return;
    const size_t count = g_quadMaskSampleCount.load(std::memory_order_relaxed);
    if (count >= g_quadMaskSamples.size()) return;
    const auto end = g_quadMaskSamples.begin() + count;
    const bool alreadySampled = std::any_of(g_quadMaskSamples.begin(), end,
        [&](const QuadMaskDrawSample& sample) { return sample.key == key; });
    lastSample = key;
    if (alreadySampled) return;

    auto& sample = g_quadMaskSamples[count];
    sample.key = key;
    if (list.activePassShared) {
        sample.frame = list.activePassShared->frameIndex.load(std::memory_order_relaxed);
        sample.scene3dFrame = list.activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed);
    }
    sample.list = list.bindingIdentity;
    sample.generation = list.recordingGeneration;
    sample.samples = plan.sampleCount;
    sample.bakedMask = plan.sampleMask;
    sample.rtvCount = plan.numRenderTargets;
    sample.dsv = plan.dsvFormat;
    sample.rtvs = plan.rtvFormats;
    sample.fields = fields;
    sample.hasPs = plan.hasPs;
    sample.psOperationsKnown = plan.ps.psv0.dxilOpsParsed;
    sample.psWritesUav = plan.ps.psv0.hasBufferUavWriteOp || plan.ps.psv0.hasTextureUavWriteOp;
    sample.primary = plan.primarySha256;
    sample.pixel = plan.psSha256;
    g_quadMaskSampleCount.store(count + 1u, std::memory_order_relaxed);
}

void IncRecordingFailures(UINT slot, HRESULT hr) noexcept
{
    GetTelemetryCollector().IncRecordingFailures(slot, hr);
}

void IncClearRtvs() noexcept { IncrementTelemetryFileCounter<&InProcessTelemetryCollector::IncClearRtvs>(); }
void IncClearDsvs() noexcept { IncrementTelemetryFileCounter<&InProcessTelemetryCollector::IncClearDsvs>(); }
void IncBarriers() noexcept { IncrementTelemetryFileCounter<&InProcessTelemetryCollector::IncBarriers>(); }
void IncCopyMem() noexcept { IncrementTelemetryFileCounter<&InProcessTelemetryCollector::IncCopyMem>(); }
void NoteSubmittedImportedCopies(UINT64 count, UINT64 bytes) noexcept
{
    if (ShouldCollectTelemetryFileSamples()) GetTelemetryCollector().NoteSubmittedImportedCopies(count, bytes);
}
void IncFrameMarkers() noexcept { IncrementTelemetryFileCounter<&InProcessTelemetryCollector::IncFrameMarkers>(); }
void IncDeferredFrameValue(std::uint8_t reason) noexcept
{
    if (ShouldCollectTelemetryFileSamples()) GetTelemetryCollector().IncDeferredFrameValue(reason);
}
void IncCompletions() noexcept { IncrementTelemetryFileCounter<&InProcessTelemetryCollector::IncCompletions>(); }
void IncTimestamps() noexcept { IncrementTelemetryFileCounter<&InProcessTelemetryCollector::IncTimestamps>(); }

void OnClose(const ActivePassSharedState* shared, bool failed) noexcept
{
    if (failed || ShouldCollectTelemetryFileSamples()) {
        GetTelemetryCollector().OnClose(shared, failed);
    }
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
    if (ShouldCollectTelemetryFileSamples()) {
        GetTelemetryCollector().RecordDirectPresent(gbDraws, isScene3dActive, presMs, reclaimMs);
    }
}

namespace {

struct FramewaitsState {
    static constexpr size_t kBins = 48u;
    std::atomic<UINT64> drawBins[kBins]{};
    std::atomic<UINT64> executeBins[kBins]{};
    std::atomic<UINT64> presentAtQpc{0ull};
    std::atomic<UINT64> presents{0ull};
};

FramewaitsState& GetFramewaitsState() noexcept
{
    static FramewaitsState state;
    return state;
}

void RecordFramewaitsBin(std::atomic<UINT64>* bins) noexcept
{
    if (!IsPhaseProfileEnabledFast()) {
        return;
    }
    FramewaitsState& state = GetFramewaitsState();
    const UINT64 presentAt = state.presentAtQpc.load(std::memory_order_relaxed);
    if (presentAt == 0ull) {
        return;
    }
    LARGE_INTEGER now{};
    if (!QueryPerformanceCounter(&now) || now.QuadPart <= 0) {
        return;
    }
    const UINT64 nowQpc = static_cast<UINT64>(now.QuadPart);
    const UINT64 elapsedMs = (nowQpc >= presentAt)
        ? ((nowQpc - presentAt) * 1000ull / QueryPerfFreqCached())
        : 0ull;
    const size_t bin = static_cast<size_t>((std::min)(elapsedMs, UINT64{FramewaitsState::kBins - 1u}));
    bins[bin].fetch_add(1ull, std::memory_order_relaxed);
}

} // namespace

void RecordFramewaitsPresent(UINT64 presentQpc) noexcept
{
    if (!IsPhaseProfileEnabledFast() || presentQpc == 0ull) {
        return;
    }
    FramewaitsState& state = GetFramewaitsState();
    state.presentAtQpc.store(presentQpc, std::memory_order_relaxed);
    state.presents.fetch_add(1ull, std::memory_order_relaxed);
}

void RecordFramewaitsExecute() noexcept
{
    RecordFramewaitsBin(GetFramewaitsState().executeBins);
}

void RecordFramewaitsDraw() noexcept
{
    RecordFramewaitsBin(GetFramewaitsState().drawBins);
}

void RecordFramewaitsDispatch() noexcept
{
    RecordFramewaitsBin(GetFramewaitsState().drawBins);
}

namespace {

void AppendFramewaitsTelemetryLine(std::string& out)
{
    FramewaitsState& state = GetFramewaitsState();
    const UINT64 presents = state.presents.load(std::memory_order_relaxed);
    if (presents == 0ull) {
        return;
    }
    char line[1024]{};
    const int head = std::snprintf(
        line, sizeof(line),
        "[pc_compat][framewaits] presents=%llu from the first millisecond on "
        "(the 48th has all that came later): draws and dispatches recorded:",
        static_cast<unsigned long long>(presents));
    if (head <= 0 || static_cast<size_t>(head) >= sizeof(line)) {
        return;
    }
    out.append(line, static_cast<size_t>(head));
    const auto appendBins = [&](const std::atomic<UINT64>* bins) noexcept {
        UINT64 counts[FramewaitsState::kBins]{};
        size_t last = 0u;
        for (size_t i = 0u; i < FramewaitsState::kBins; ++i) {
            counts[i] = bins[i].load(std::memory_order_relaxed);
            if (counts[i] != 0ull) {
                last = i + 1u;
            }
        }
        if (last == 0u) {
            last = 1u;
        }
        for (size_t i = 0u; i < last; ++i) {
            char num[32]{};
            const int n = std::snprintf(num, sizeof(num), " %llu",
                static_cast<unsigned long long>(counts[i]));
            if (n > 0) {
                out.append(num, static_cast<size_t>(n));
            }
        }
    };
    appendBins(state.drawBins);
    out.append("; ExecuteCommandLists begun:");
    appendBins(state.executeBins);
    out.push_back('\n');
}

} // namespace

} // namespace pc_compat::d3d12_internal
