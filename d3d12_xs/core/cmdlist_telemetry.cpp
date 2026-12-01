#include "d3d12_xs_internal.h"
#include "cmdlist_telemetry.h"
#include "queue_state/queue_recorded_sync.h"
#include "queue_state/queue_execution_metrics.h"
#include "../scarlett_command_allocator.h"
#include "../scarlett_fence.h"
#include "../scarlett_native_transfers.h"
#include "../memory/scarlett_texture_readback.h"
#include "../memory/scarlett_translated_page_directory.h"
#include "../memory/scarlett_upload_policy.h"
#include "../translated/translated_ambient_pass.h"
#include "../translated/translated_depth_plane_blit.h"
#include "uma/uma_buffer_refresh.h"
#include "../scarlett_gpu_written_tracker.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <unordered_map>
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
    if (ShouldBypassEnvVarCache()) {
        return Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE");
    }
    static const bool s_enabled = Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE");
    return s_enabled;
}

bool IsTraceListIdentityEnabledFast() noexcept
{
    if (ShouldBypassEnvVarCache()) {
        return Enabled(L"PC_COMPAT_D3D12_TRACE_LIST_IDENTITY");
    }
    static const bool s_enabled = Enabled(L"PC_COMPAT_D3D12_TRACE_LIST_IDENTITY");
    return s_enabled;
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

struct CrashStackBuf {
    char data[4096]{};
    size_t len = 0u;

    void AppendChar(char c) noexcept
    {
        if (len + 1u < sizeof(data)) {
            data[len++] = c;
            data[len] = '\0';
        }
    }

    void AppendStr(const char* s) noexcept
    {
        if (!s) {
            return;
        }
        while (*s && len + 1u < sizeof(data)) {
            data[len++] = *s++;
        }
        data[len] = '\0';
    }

    void AppendU64(UINT64 v) noexcept
    {
        char tmp[24];
        size_t n = 0u;
        do {
            tmp[n++] = static_cast<char>('0' + (v % 10ull));
            v /= 10ull;
        } while (v != 0ull && n < sizeof(tmp));
        while (n > 0u) {
            AppendChar(tmp[--n]);
        }
    }

    void AppendHex(UINT64 v, size_t minDigits = 1u) noexcept
    {
        static constexpr char kHex[] = "0123456789ABCDEF";
        char tmp[16];
        size_t n = 0u;
        do {
            tmp[n++] = kHex[v & 0xFu];
            v >>= 4u;
        } while ((v != 0ull || n < minDigits) && n < sizeof(tmp));
        while (n > 0u) {
            AppendChar(tmp[--n]);
        }
    }

    void AppendModuleAndRva(UINT_PTR addr) noexcept
    {
        if (addr == 0u) {
            AppendStr("null+0x0");
            return;
        }
        HMODULE mod = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(addr),
                &mod) || !mod) {
            AppendStr("unknown+0x");
            AppendHex(static_cast<UINT64>(addr), 1u);
            return;
        }
        wchar_t modPath[MAX_PATH]{};
        const DWORD pathLen = GetModuleFileNameW(mod, modPath, static_cast<DWORD>(std::size(modPath)));
        if (pathLen == 0u || pathLen >= std::size(modPath)) {
            AppendStr("mod@0x");
            AppendHex(static_cast<UINT64>(reinterpret_cast<UINT_PTR>(mod)), 1u);
        } else {
            DWORD baseStart = 0u;
            for (DWORD i = 0u; i < pathLen; ++i) {
                if (modPath[i] == L'\\' || modPath[i] == L'/') {
                    baseStart = i + 1u;
                }
            }
            for (DWORD i = baseStart; i < pathLen; ++i) {
                const wchar_t wc = modPath[i];
                AppendChar((wc >= 0x20 && wc <= 0x7E) ? static_cast<char>(wc) : '?');
            }
        }
        AppendStr("+0x");
        const UINT_PTR modBase = reinterpret_cast<UINT_PTR>(mod);
        const UINT64 rva = (addr >= modBase) ? static_cast<UINT64>(addr - modBase) : static_cast<UINT64>(addr);
        AppendHex(rva, 1u);
    }
};

__declspec(noinline) size_t CaptureCrashFramesFromContext(
    const CONTEXT* srcCtx,
    UINT_PTR exceptionAddr,
    UINT_PTR* outFrames,
    size_t maxFrames) noexcept
{
    size_t count = 0u;
    if (!outFrames || maxFrames == 0u) {
        return 0u;
    }
#if defined(_M_AMD64)
    if (srcCtx) {
        CONTEXT ctx{};
        __try {
            ctx = *srcCtx;
            if (ctx.Rip != 0ull) {
                outFrames[count++] = static_cast<UINT_PTR>(ctx.Rip);
            } else if (exceptionAddr != 0u) {
                outFrames[count++] = exceptionAddr;
            }
            while (count < maxFrames && ctx.Rip != 0ull) {
                DWORD64 imageBase = 0ull;
                PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
                if (fn) {
                    PVOID handlerData = nullptr;
                    DWORD64 establisherFrame = 0ull;
                    RtlVirtualUnwind(
                        UNW_FLAG_NHANDLER,
                        imageBase,
                        ctx.Rip,
                        fn,
                        &ctx,
                        &handlerData,
                        &establisherFrame,
                        nullptr);
                } else {
                    if (ctx.Rsp < 0x10000ull || (ctx.Rsp & 7ull) != 0ull) {
                        break;
                    }
                    const DWORD64 retAddr = *reinterpret_cast<const DWORD64*>(static_cast<UINT_PTR>(ctx.Rsp));
                    ctx.Rip = retAddr;
                    ctx.Rsp += 8ull;
                }
                if (ctx.Rip == 0ull) {
                    break;
                }
                outFrames[count++] = static_cast<UINT_PTR>(ctx.Rip);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
#else
    (void)srcCtx;
#endif
    if (count == 0u && exceptionAddr != 0u) {
        outFrames[count++] = exceptionAddr;
    }
    if (count < 2u && count < maxFrames) {
        void* bt[16]{};
        const USHORT captured = RtlCaptureStackBackTrace(0u, static_cast<ULONG>(std::size(bt)), bt, nullptr);
        for (USHORT i = 0u; i < captured && count < maxFrames; ++i) {
            const UINT_PTR pc = reinterpret_cast<UINT_PTR>(bt[i]);
            if (pc != 0u && (count == 0u || outFrames[count - 1u] != pc)) {
                outFrames[count++] = pc;
            }
        }
    }
    return count;
}

bool WriteRawAppendFile(const wchar_t* path, const char* data, DWORD bytes) noexcept
{
    if (!path || path[0] == L'\0' || !data || bytes == 0u) {
        return false;
    }
    HANDLE h = CreateFileW(
        path,
        FILE_APPEND_DATA | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER zero{};
    SetFilePointerEx(h, zero, nullptr, FILE_END);
    DWORD totalWritten = 0u;
    bool ok = true;
    while (totalWritten < bytes) {
        DWORD written = 0u;
        if (!WriteFile(h, data + totalWritten, bytes - totalWritten, &written, nullptr) || written == 0u) {
            ok = false;
            break;
        }
        totalWritten += written;
    }
    FlushFileBuffers(h);
    CloseHandle(h);
    return ok;
}

struct CrashTelemetryPathCache {
    std::atomic<uint32_t> state{0u}; // 0=empty, 1=writing, 2=ready
    wchar_t path[2048]{};
};

CrashTelemetryPathCache& GetCrashTelemetryPathCache() noexcept
{
    static CrashTelemetryPathCache s_cache{};
    return s_cache;
}

void CacheTelemetryPathForCrash(const wchar_t* src, size_t len) noexcept
{
    if (!src || len == 0u || len >= std::size(GetCrashTelemetryPathCache().path)) {
        return;
    }
    auto& cache = GetCrashTelemetryPathCache();
    if (cache.state.load(std::memory_order_acquire) == 2u && !ShouldBypassEnvVarCache()) {
        return;
    }
    uint32_t expected = cache.state.load(std::memory_order_relaxed);
    if (expected == 1u) {
        return;
    }
    if (!cache.state.compare_exchange_strong(expected, 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        return;
    }
    std::memcpy(cache.path, src, len * sizeof(wchar_t));
    cache.path[len] = L'\0';
    cache.state.store(2u, std::memory_order_release);
}

class InProcessTelemetryCollector;
std::atomic<InProcessTelemetryCollector*> g_liveTelemetryCollector{nullptr};
std::atomic<bool> g_fatalFilterInstalled{false};
std::atomic<LPTOP_LEVEL_EXCEPTION_FILTER> g_prevUnhandledFilter{nullptr};
std::atomic<LONG> g_fatalCrashHandling{0};

void EnsureFatalCrashTelemetryFilterInstalled() noexcept;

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
    double presMaxMs = 0.0;
    double reclaimSumMs = 0.0;
    double reclaimMaxMs = 0.0;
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
        presMaxMs = 0.0;
        reclaimSumMs = 0.0;
        reclaimMaxMs = 0.0;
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
            if (presMs > presMaxMs) {
                presMaxMs = presMs;
            }
        }
        if (reclaimMs >= 0.0 && std::isfinite(reclaimMs)) {
            reclaimSumMs += reclaimMs;
            if (reclaimMs > reclaimMaxMs) {
                reclaimMaxMs = reclaimMs;
            }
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
    double presMaxMs = 0.0;
    double reclaimSumMs = 0.0;
    double reclaimMaxMs = 0.0;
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
        g_liveTelemetryCollector.store(this, std::memory_order_release);
        EnsureFatalCrashTelemetryFilterInstalled();
    }

    ~InProcessTelemetryCollector() noexcept
    {
        g_liveTelemetryCollector.store(nullptr, std::memory_order_release);
        if (!exitFlushed_.load(std::memory_order_acquire)) {
            Flush(true);
        } else {
            StopAsyncWorker();
        }
    }

    void AppendCrashSafeTelemetrySnapshot(CrashStackBuf& buf) const noexcept
    {
        const UINT64 now = QueryPerfNow();
        const UINT64 freq = QueryPerfFreqCached();
        const UINT64 elapsedMs = (freq > 0ull && now >= startQpc_)
            ? ((now - startQpc_) * 1000ull) / freq
            : 0ull;
        const auto ticksToMs = [freq](UINT64 ticks) noexcept -> UINT64 {
            return (freq > 0ull) ? ((ticks * 1000ull) / freq) : 0ull;
        };

        const auto& phase = GetPhaseProfileCounters();
        const UINT64 phaseCloses = phase.closeCount.load(std::memory_order_relaxed);
        const UINT64 flushMs = ticksToMs(phase.closeFlushTicks.load(std::memory_order_relaxed));
        const UINT64 sweepMs = ticksToMs(phase.sweepTicks.load(std::memory_order_relaxed));
        const UINT64 tryDispatchMs = ticksToMs(phase.tryDispatchTicks.load(std::memory_order_relaxed));
        const UINT64 defFlushMs = ticksToMs(phase.deferredFlushTicks.load(std::memory_order_relaxed));

        bool lockAcquired = false;
        UINT64 presents = 0ull;
        UINT64 frames3d = 0ull;
        const UINT64 latestFc = latestFrameCounter_.load(std::memory_order_relaxed);
        const UINT64 latestGbTot = latestGbDrawsTotal_.load(std::memory_order_relaxed);
        if (TryAcquireSRWLockShared(&frameLock_) != 0) {
            lockAcquired = true;
            presents = allFrames_.totalFrames;
            frames3d = scene3dFrames_.totalFrames;
            ReleaseSRWLockShared(&frameLock_);
        }

        buf.AppendStr("[pc_compat][fatal_telemetry_snapshot] pid=");
        buf.AppendU64(static_cast<UINT64>(GetCurrentProcessId()));
        buf.AppendStr(" elapsed_ms=");
        buf.AppendU64(elapsedMs);
        buf.AppendStr(" presents=");
        buf.AppendU64(presents);
        buf.AppendStr(" frames_3d=");
        buf.AppendU64(frames3d);
        buf.AppendStr(" frame_counter=");
        buf.AppendU64(latestFc);
        buf.AppendStr(" gb_draws_total=");
        buf.AppendU64(latestGbTot);
        buf.AppendStr(" closes=");
        buf.AppendU64(SumCounter(&CounterStripe::closes));
        buf.AppendStr(" close_fail=");
        buf.AppendU64(SumCounter(&CounterStripe::closeFailures));
        buf.AppendStr(" rec_fail=");
        buf.AppendU64(SumCounter(&CounterStripe::recordingFailures));
        buf.AppendStr(" phase_closes=");
        buf.AppendU64(phaseCloses);
        buf.AppendStr(" flush_ms=");
        buf.AppendU64(flushMs);
        buf.AppendStr(" sweep_ms=");
        buf.AppendU64(sweepMs);
        buf.AppendStr(" try_dispatch_ms=");
        buf.AppendU64(tryDispatchMs);
        buf.AppendStr(" def_flush_ms=");
        buf.AppendU64(defFlushMs);
        buf.AppendStr(" frame_lock_busy=");
        buf.AppendU64(lockAcquired ? 0ull : 1ull);
        buf.AppendChar('\n');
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
        if (ShouldBypassEnvVarCache()) {
            EnsureFatalCrashTelemetryFilterInstalled();
        }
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

    void RecordDirectPresentWithDt(double dtMs, UINT64 gbDraws, bool isScene3dActive,
                                   double presMs, double reclaimMs) noexcept
    {
        if (ShouldBypassEnvVarCache()) {
            EnsureFatalCrashTelemetryFilterInstalled();
        }
        SrwExclusiveGuard lock(frameLock_);
        if (!hasDirectPresent_) {
            allFrames_.Reset();
            scene3dFrames_.Reset();
            Reset3dGapLocked();
            hasDirectPresent_ = true;
            hasDirectPresentAtomic_.store(true, std::memory_order_release);
            lastPresentQpc_ = QueryPerfNow();
        }
        allFrames_.Record(dtMs, presMs, reclaimMs, gbDraws);
        const bool is3d = (gbDraws > 0ull || isScene3dActive);
        if (is3d) {
            scene3dFrames_.Record(dtMs, presMs, reclaimMs, gbDraws);
        }
        Record3dGapLocked(is3d, dtMs);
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
        if (ShouldBypassEnvVarCache()) {
            EnsureFatalCrashTelemetryFilterInstalled();
        }
        thread_local UINT64 tlLocalCloses = 0ull;
        const UINT64 localCloses = ++tlLocalCloses;
        bool frameAdvanced = false;
        if (shared) {
            const UINT64 fc = shared->frameCounter.load(std::memory_order_relaxed);
            if (fc != cachedObservedFrameCounter_.load(std::memory_order_relaxed)) {
                if (hasDirectPresentAtomic_.load(std::memory_order_acquire)) {
                    // Fast lock-free path once PresentX owns frame timing: at most one thread
                    // snapshots the 6 scene3d counters per frame with zero SRWLOCK or QPC calls.
                    if (cachedObservedFrameCounter_.exchange(fc, std::memory_order_relaxed) != fc) {
                        latestFrameCounter_.store(fc, std::memory_order_relaxed);
                        latestScene3dPresented_.store(
                            shared->scene3dFramesPresented.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
                        latestGbDrawsTotal_.store(0ull, std::memory_order_relaxed);
                        latestCullHdrs_.store(0ull, std::memory_order_relaxed);
                        latestMatricesMatched_.store(0ull, std::memory_order_relaxed);
                        latestUnmatched_.store(0ull, std::memory_order_relaxed);
                    }
                } else {
                    const UINT64 now = QueryPerfNow();
                    const double msPerTick = 1000.0 / static_cast<double>(QueryPerfFreqCached());
                    const UINT64 gbTotal = 0ull;
                    const UINT64 cullHdrs = 0ull;
                    const UINT64 matMatched = 0ull;
                    const UINT64 unmatched = 0ull;
                    const UINT64 s3dPres = shared->scene3dFramesPresented.load(std::memory_order_relaxed);
                    const UINT64 translated3dNow =
                        shared->translated3dDrawsThisFrame.load(std::memory_order_relaxed);
                    const bool is3dActive =
                        shared->HasGBufferGeometryThisFrame() ||
                        shared->deferredPassThisFrame.load(std::memory_order_relaxed) ||
                        (translated3dNow > 0ull);
                    latestFrameCounter_.store(fc, std::memory_order_relaxed);
                    latestScene3dPresented_.store(s3dPres, std::memory_order_relaxed);
                    latestGbDrawsTotal_.store(gbTotal, std::memory_order_relaxed);
                    latestCullHdrs_.store(cullHdrs, std::memory_order_relaxed);
                    latestMatricesMatched_.store(matMatched, std::memory_order_relaxed);
                    latestUnmatched_.store(unmatched, std::memory_order_relaxed);
                    {
                        SrwExclusiveGuard lock(frameLock_);
                        if (!hasDirectPresent_ && fc > lastObservedFrameCounter_) {
                            const UINT64 deltaFrames = fc - lastObservedFrameCounter_;
                            const UINT64 deltaGbDraws = (gbTotal >= lastObservedGbDrawsTotal_)
                                ? (gbTotal - lastObservedGbDrawsTotal_) : 0ull;
                            const UINT64 translated3dDelta =
                                pendingTranslated3dDraws_.exchange(0ull, std::memory_order_acq_rel);
                            const UINT64 effective3dDraws =
                                (deltaGbDraws > 0ull) ? deltaGbDraws : translated3dDelta;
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
                            lastObservedGbDrawsTotal_ = gbTotal;
                            frameAdvanced = true;
                        }
                    }
                    cachedObservedFrameCounter_.store(fc, std::memory_order_relaxed);
                }
            }
        }
        if (frameAdvanced || (localCloses & 1023ull) == 0ull) {
            const UINT64 now = QueryPerfNow();
            if (ShouldPeriodicFlush(now)) {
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
        const std::wstring* pathPtr = nullptr;
        if (ShouldBypassEnvVarCache()) {
            uncachedPath = ReadTelemetryFilePathUncached();
            pathPtr = &uncachedPath;
        } else {
            pathPtr = &GetTelemetryFilePathCachedRef();
        }
        const std::wstring& path = *pathPtr;
        if (path.empty()) {
            return;
        }
        CacheTelemetryPathForCrash(path.c_str(), path.size());
        EnsureFatalCrashTelemetryFilterInstalled();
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
            const double flushMs = static_cast<double>(phase.closeFlushTicks.load(std::memory_order_relaxed)) * msPerTick;
            const double refreshMs = static_cast<double>(phase.closeRefreshTicks.load(std::memory_order_relaxed)) * msPerTick;
            const double nativeCloseMs = static_cast<double>(phase.closeNativeTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 computeDispatches = phase.computeDispatchCount.load(std::memory_order_relaxed);
            const double computeMs = static_cast<double>(phase.computeDispatchTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 matExtractCount = phase.materialExtractCount.load(std::memory_order_relaxed);
            const double matExtractMs = static_cast<double>(phase.materialExtractTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 defFlushCount = phase.deferredFlushCount.load(std::memory_order_relaxed);
            const double defFlushMs = static_cast<double>(phase.deferredFlushTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 sweepCount = phase.sweepCount.load(std::memory_order_relaxed);
            const double sweepMs = static_cast<double>(phase.sweepTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 batchFlushCount = phase.batchFlushCount.load(std::memory_order_relaxed);
            const double batchFlushMs = static_cast<double>(phase.batchFlushTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 tryDispatchCount = phase.tryDispatchCount.load(std::memory_order_relaxed);
            const double tryDispatchMs = static_cast<double>(phase.tryDispatchTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 cbvStageCount = phase.cbvStageCount.load(std::memory_order_relaxed);
            const double cbvStageMs = static_cast<double>(phase.cbvStageTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 srvWriteCount = phase.srvWriteCount.load(std::memory_order_relaxed);
            const double srvWriteMs = static_cast<double>(phase.srvWriteTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 copyDescCount = phase.copyDescCount.load(std::memory_order_relaxed);
            const double copyDescMs = static_cast<double>(phase.copyDescTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 execListsCount = phase.execListsCount.load(std::memory_order_relaxed);
            const double execListsMs = static_cast<double>(phase.execListsTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 csmPassCount = phase.csmPassCount.load(std::memory_order_relaxed);
            const double csmPassMs = static_cast<double>(phase.csmPassTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 deferredPassCount = phase.deferredPassCount.load(std::memory_order_relaxed);
            const double deferredPassMs = static_cast<double>(phase.deferredPassTicks.load(std::memory_order_relaxed)) * msPerTick;
            const auto& fenceProf = pc_compat::GetScarlettFenceWaitProfile();
            const UINT64 fenceWaitCount = fenceProf.callCount.load(std::memory_order_relaxed);
            const UINT64 fenceNullEventCount = fenceProf.nullEventCount.load(std::memory_order_relaxed);
            const double fenceWaitMs = static_cast<double>(fenceProf.ticks.load(std::memory_order_relaxed)) * msPerTick;

            FrameSeriesSnapshot& allSnap = allSnapScratch_;
            FrameSeriesSnapshot& s3dSnap = s3dSnapScratch_;
            bool directPresent = false;
            UINT64 latestFc = 0ull, latestS3dPres = 0ull, latestGbTot = 0ull;
            UINT64 latestCull = 0ull, latestMatched = 0ull, latestUnm = 0ull;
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
                dst.presMaxMs = src.presMaxMs;
                dst.reclaimSumMs = src.reclaimSumMs;
                dst.reclaimMaxMs = src.reclaimMaxMs;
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
            latestGbTot = latestGbDrawsTotal_.load(std::memory_order_relaxed);
            latestCull = latestCullHdrs_.load(std::memory_order_relaxed);
            latestMatched = latestMatricesMatched_.load(std::memory_order_relaxed);
            latestUnm = latestUnmatched_.load(std::memory_order_relaxed);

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
                "[pc_compat][phase_profile] closes=%llu flush=%.2fms refresh=%.2fms nativeClose=%.2fms "
                "computeDispatches=%llu compute=%.2fms matExtract=%llu(%.2fms) defFlush=%llu(%.2fms) "
                "sweep=%llu(%.2fms) batchFlush=%llu(%.2fms) tryDispatch=%llu(%.2fms)\n",
                static_cast<unsigned long long>(phaseCloses),
                flushMs, refreshMs, nativeCloseMs,
                static_cast<unsigned long long>(computeDispatches), computeMs,
                static_cast<unsigned long long>(matExtractCount), matExtractMs,
                static_cast<unsigned long long>(defFlushCount), defFlushMs,
                static_cast<unsigned long long>(sweepCount), sweepMs,
                static_cast<unsigned long long>(batchFlushCount), batchFlushMs,
                static_cast<unsigned long long>(tryDispatchCount), tryDispatchMs));
            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][compute_subphase] udResolve=%.2fms tblUma=%.2fms matDirty=%.2fms "
                "bindlessUma=%.2fms uavShadow=%.2fms nativeRec=%.2fms fallback=%.2fms\n",
                static_cast<double>(phase.computeSubUdResolveTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<double>(phase.computeSubTblUmaTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<double>(phase.computeSubMatDirtyTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<double>(phase.computeSubBindlessUmaTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<double>(phase.computeSubUavShadowTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<double>(phase.computeSubNativeRecTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<double>(phase.computeSubFallbackTicks.load(std::memory_order_relaxed)) * msPerTick));
            if (const auto pageDir = pc_compat::ScarlettTranslatedPageDirectory::GetPrimaryInstance()) {
                const auto sm = pageDir->SnapshotStats();
                appendFmt(std::snprintf(
                    line, sizeof(line),
                    "[pc_compat][slot_memory_telemetry] init=%u ready=%u cpuFault=%u synced=%u "
                    "copies=%u active=%u titleBufs=%u arenas=%u pages=%u arenaPages=%u heaps=%u "
                    "faultsDrained=%llu faultPages=%llu dirSyncs=%llu dirChunks=%llu "
                    "arenaUploads=%llu dwordsMerged=%llu openedWr=%llu unreg=%llu bvhReady=%u pendingFaults=%u residentFaultArena=%u faultRefresh=%llu faultRetry=%llu arenaRead4k=%llu arenaSkip4k=%llu arenaReadFail=%llu retrySuppressed=%llu submitRefresh=%llu submitRefreshFail=%llu\n",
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
                    static_cast<unsigned long long>(sm.arenaSubmitRefreshFailures)));
                appendFmt(std::snprintf(
                    line, sizeof(line),
                    "[pc_compat][arena_refresh_telemetry] initialSnapshots=%llu initialRead4k=%llu existingRead4k=%llu readCalls=%llu submitInitial=%llu submitExisting=%llu journal(ok=%llu fail=%llu clean=%llu) submitJournal(ok=%llu fail=%llu clean=%llu)\n",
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
                    static_cast<unsigned long long>(sm.arenaSubmitJournalCleanPages)));
            }
            {
                const auto amb = pc_compat::ScarlettTranslatedAmbientPass::SnapshotGlobalTelemetry();
                appendFmt(std::snprintf(
                    line, sizeof(line),
                    "[pc_compat][ambient_fallback_telemetry] radiance=%llu resolve=%llu air=%llu active=%u "
                    "matchedPso=%llu seen=%llu ind=%llu resFail=%llu shapeFail=%llu noHist=%llu "
                    "leftOut(rt=%llu act=%llu disp=%llu)\n",
                    static_cast<unsigned long long>(amb.radiance),
                    static_cast<unsigned long long>(amb.resolve),
                    static_cast<unsigned long long>(amb.air),
                    amb.active ? 1u : 0u,
                    static_cast<unsigned long long>(amb.matchedPso),
                    static_cast<unsigned long long>(amb.dispatchesSeen),
                    static_cast<unsigned long long>(amb.indirectSeen),
                    static_cast<unsigned long long>(amb.resolveFail),
                    static_cast<unsigned long long>(amb.shapeFail),
                    static_cast<unsigned long long>(amb.noHistorySkip),
                    static_cast<unsigned long long>(amb.leftOutRtResolvePso),
                    static_cast<unsigned long long>(amb.leftOutActivateRaysPso),
                    static_cast<unsigned long long>(amb.leftOutDispatches)));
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
                "srvDedup=%llu copyDesc=%llu(%.2fms) execLists=%llu(%.2fms) fenceWait=%llu/%llu(%.2fms) "
                "csmPass=%llu(%.2fms) deferredPass=%llu(%.2fms)\n",
                static_cast<unsigned long long>(cbvStageCount), cbvStageMs,
                static_cast<unsigned long long>(srvWriteCount), srvWriteMs,
                static_cast<unsigned long long>(GetSrvWriteDedupHits()),
                static_cast<unsigned long long>(copyDescCount), copyDescMs,
                static_cast<unsigned long long>(execListsCount), execListsMs,
                static_cast<unsigned long long>(fenceWaitCount),
                static_cast<unsigned long long>(fenceNullEventCount), fenceWaitMs,
                static_cast<unsigned long long>(csmPassCount), csmPassMs,
                static_cast<unsigned long long>(deferredPassCount), deferredPassMs));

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

            AppendExecSubphaseAndVramTelemetryLines(out, msPerTick);
            {
                const auto allocStats = pc_compat::ScarlettCommandAllocator::GetRebuildStats();
                appendFmt(std::snprintf(
                    line, sizeof(line),
                    "[pc_compat][cmd_alloc_telemetry] "
                    "allocCreated=%llu allocResets=%llu allocRebuilds=%llu allocFail=%llu "
                    "allocFenceSkips=%llu allocClosedOpen=%llu allocMaxRes=%u allocThresh=%u "
                    "openList(kept=%llu resetSkip=%llu closeMismatch=%llu closeExec=%llu closeDestroy=%llu)\n",
                    static_cast<unsigned long long>(allocStats.createdCount),
                    static_cast<unsigned long long>(allocStats.totalResets),
                    static_cast<unsigned long long>(allocStats.rebuildCount),
                    static_cast<unsigned long long>(allocStats.rebuildFailures),
                    static_cast<unsigned long long>(allocStats.deferredFenceSkips),
                    static_cast<unsigned long long>(allocStats.deferredOpenClosed),
                    static_cast<unsigned>(allocStats.maxResetCount),
                    static_cast<unsigned>(allocStats.threshold),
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
                    "[pc_compat][compute_prewarm] queued=%llu outstanding=%llu ready=%llu failed=%llu cancelled=%llu\n",
                    static_cast<unsigned long long>(prewarm.queued),
                    static_cast<unsigned long long>(prewarm.outstanding),
                    static_cast<unsigned long long>(prewarm.ready),
                    static_cast<unsigned long long>(prewarm.failed),
                    static_cast<unsigned long long>(prewarm.cancelled)));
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
                    char bufRefLine[512]{};
                    if (FormatUmaBufferRefreshTelemetry(bufRefLine, sizeof(bufRefLine)) && bufRefLine[0] != '\0') {
                        out.append(bufRefLine);
                        out.push_back('\n');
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
                        "bSweep(ovf=%llu frm=%llu z=%llu inc=%llu)\n",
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
                        static_cast<unsigned long long>(ms.bindlessIncDrains)));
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
                "[pc_compat][scene3d_counters] frame_counter=%llu scene3d_presented=%llu gb_draws_total=%llu "
                "cull_hdrs=%llu matrices_matched=%llu unmatched=%llu "
                "unmA_noFb=%llu unmA_noCh=%llu unmA_tagMiss=%llu unmBCD_noInst=%llu unmBCD_noRaw=%llu\n",
                static_cast<unsigned long long>(latestFc),
                static_cast<unsigned long long>(latestS3dPres),
                static_cast<unsigned long long>(latestGbTot),
                static_cast<unsigned long long>(latestCull),
                static_cast<unsigned long long>(latestMatched),
                static_cast<unsigned long long>(latestUnm),
                static_cast<unsigned long long>(phase.unmatchedPathA_noFbOff.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(phase.unmatchedPathA_noChunk.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(phase.unmatchedPathA_tagMiss.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(phase.unmatchedPathBCD_noInst.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(phase.unmatchedPathBCD_noRawWorld.load(std::memory_order_relaxed))));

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
    UINT64 lastObservedGbDrawsTotal_ = 0ull;
    std::atomic<UINT64> latestFrameCounter_{0ull};
    std::atomic<UINT64> latestScene3dPresented_{0ull};
    std::atomic<UINT64> latestGbDrawsTotal_{0ull};
    std::atomic<UINT64> latestCullHdrs_{0ull};
    std::atomic<UINT64> latestMatricesMatched_{0ull};
    std::atomic<UINT64> latestUnmatched_{0ull};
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

LONG WINAPI FatalCrashUnhandledExceptionFilter(EXCEPTION_POINTERS* ep) noexcept
{
    if (g_fatalCrashHandling.exchange(1, std::memory_order_acq_rel) != 0) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const wchar_t* path = nullptr;
    wchar_t fallbackPath[2048]{};
    auto& pathCache = GetCrashTelemetryPathCache();
    if (pathCache.state.load(std::memory_order_acquire) == 2u && pathCache.path[0] != L'\0') {
        path = pathCache.path;
    } else {
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_TELEMETRY_FILE", fallbackPath, static_cast<DWORD>(std::size(fallbackPath)));
        if (len > 0u && len < std::size(fallbackPath)) {
            path = fallbackPath;
        }
    }

    if (path && path[0] != L'\0') {
        const DWORD code = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionCode : 0u;
        const UINT_PTR addr = (ep && ep->ExceptionRecord)
            ? reinterpret_cast<UINT_PTR>(ep->ExceptionRecord->ExceptionAddress)
            : 0u;
        const DWORD tid = GetCurrentThreadId();
        const CONTEXT* ctx = ep ? ep->ContextRecord : nullptr;

        CrashStackBuf buf{};
        buf.AppendStr("[pc_compat][fatal_crash] code=0x");
        buf.AppendHex(code, 8u);
        buf.AppendStr(" addr=0x");
        buf.AppendHex(static_cast<UINT64>(addr), 16u);
        buf.AppendStr(" tid=0x");
        buf.AppendHex(tid, 1u);
        buf.AppendStr(" mod=");
        buf.AppendModuleAndRva(addr);

        UINT_PTR frames[12]{};
        const size_t frameCount = CaptureCrashFramesFromContext(ctx, addr, frames, std::size(frames));
        buf.AppendStr(" stack=[");
        for (size_t i = 0u; i < frameCount; ++i) {
            if (i > 0u) {
                buf.AppendStr(", ");
            }
            buf.AppendModuleAndRva(frames[i]);
        }
        buf.AppendChar(']');
#if defined(_M_AMD64)
        if (ctx) {
            buf.AppendStr(" rsp=0x");
            buf.AppendHex(ctx->Rsp, 16u);
        }
#endif
        if (ep && ep->ExceptionRecord &&
            (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) &&
            ep->ExceptionRecord->NumberParameters >= 2u) {
            const ULONG_PTR op = ep->ExceptionRecord->ExceptionInformation[0];
            const ULONG_PTR va = ep->ExceptionRecord->ExceptionInformation[1];
            buf.AppendStr(" av=");
            buf.AppendChar(op == 0u ? 'r' : (op == 1u ? 'w' : (op == 8u ? 'x' : '?')));
            buf.AppendStr("@0x");
            buf.AppendHex(static_cast<UINT64>(va), 16u);
        }
        buf.AppendChar('\n');

        if (const auto* collector = g_liveTelemetryCollector.load(std::memory_order_acquire)) {
            collector->AppendCrashSafeTelemetrySnapshot(buf);
        }

        WriteRawAppendFile(path, buf.data, static_cast<DWORD>(buf.len));
    }

    const LPTOP_LEVEL_EXCEPTION_FILTER prev = g_prevUnhandledFilter.load(std::memory_order_acquire);
    LONG result = EXCEPTION_CONTINUE_SEARCH;
    if (prev && prev != &FatalCrashUnhandledExceptionFilter) {
        result = prev(ep);
    }
    g_fatalCrashHandling.store(0, std::memory_order_release);
    return result;
}

void EnsureFatalCrashTelemetryFilterInstalled() noexcept
{
    if (g_fatalFilterInstalled.load(std::memory_order_acquire) && !ShouldBypassEnvVarCache()) {
        return;
    }
    const DWORD lastErr = GetLastError();
    wchar_t pathBuf[2048]{};
    const DWORD len = GetEnvironmentVariableW(
        L"PC_COMPAT_TELEMETRY_FILE", pathBuf, static_cast<DWORD>(std::size(pathBuf)));
    SetLastError(lastErr);
    if (len == 0u || len >= std::size(pathBuf)) {
        return;
    }
    CacheTelemetryPathForCrash(pathBuf, static_cast<size_t>(len));
    bool expected = false;
    if (g_fatalFilterInstalled.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        LPTOP_LEVEL_EXCEPTION_FILTER prev = SetUnhandledExceptionFilter(&FatalCrashUnhandledExceptionFilter);
        if (prev != &FatalCrashUnhandledExceptionFilter) {
            g_prevUnhandledFilter.store(prev, std::memory_order_release);
        }
    }
}

// Arm the non-swallowing fatal crash telemetry filter on DLL load when PC_COMPAT_TELEMETRY_FILE is set.
const bool g_fatalCrashFilterInit = []() noexcept {
    EnsureFatalCrashTelemetryFilterInstalled();
    return true;
}();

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

void RecordPresentTelemetryWithDt(double dtMs, UINT64 gbDraws, bool isScene3dActive,
                                  double presMs, double reclaimMs) noexcept
{
    GetTelemetryCollector().RecordDirectPresentWithDt(dtMs, gbDraws, isScene3dActive, presMs, reclaimMs);
}

} // namespace pc_compat::d3d12_internal
