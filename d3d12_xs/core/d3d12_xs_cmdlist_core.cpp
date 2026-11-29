#include "d3d12_xs_internal.h"
#include "../scarlett_command_allocator.h"
#include "../scarlett_fence.h"
#include "../scarlett_native_transfers.h"
#include "../memory/scarlett_texture_readback.h"
#include "../memory/scarlett_translated_page_directory.h"
#include "../memory/scarlett_upload_policy.h"
#include "../translated/translated_ambient_pass.h"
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

void GetTranslatedGraphicsTelemetrySnapshot(
    UINT64& execIndexed, UINT64& execInstanced, UINT64& execMesh, UINT64& skipped, UINT64& noOverlay) noexcept;
void GetTranslatedGraphicsSkipBreakdown(
    pc_compat::translated_gfx::TranslatedGraphicsSkipBreakdown& out) noexcept;
void FormatTranslatedIndirectSkipSummary(char* outBuf, size_t outBufBytes) noexcept;
void GetTranslatedGfxTableResolveErrorCounts(UINT64& outOom, UINT64& outInv) noexcept;
void InvalidateTranslatedGfxOmState(const ScarlettCommandList* list) noexcept;
void DumpDeviceRemovedForensics(ID3D12Device* dev, const char* contextTag) noexcept;
UINT64 GetSrvWriteDedupHits() noexcept;

struct ScarlettRecordedValueWait {
    UINT64 resolvedAddress = 0ull;
    UINT64 referenceValue = 0ull;
    UINT64 maskValue = ~0ull;
    UINT comparison = 7u;
    bool is64Bit = true;
};

struct ScarlettRecordedValueWrite {
    UINT64 resolvedAddress = 0ull;
    UINT64 value = 0ull;
    bool is64Bit = true;
    bool needsDeferredPublish = false;
};

void FlushHeldSubmissionsForCommandList(const ScarlettCommandList* list) noexcept;

namespace cmdlist3d {
bool FormatUmaMemoryDomainTelemetry(char* outBuf, size_t outBufBytes) noexcept;
} // namespace cmdlist3d

namespace {

struct UmaCopySyncTelemetry {
    std::atomic<UINT64> bufCpuSrc{0ull};
    std::atomic<UINT64> bufGpuSrc{0ull};
    std::atomic<UINT64> bufDstMirror{0ull};
    std::atomic<UINT64> texCpuSrc{0ull};
    std::atomic<UINT64> texGpuSrc{0ull};
    std::atomic<UINT64> texSubSrc{0ull};
    std::atomic<UINT64> cpuBytes{0ull};
    std::atomic<UINT64> gpuUploadSlabs{0ull};
    std::atomic<UINT64> stdUploadSlabs{0ull};
    std::atomic<UINT64> barCopyBytes{0ull};
    std::atomic<UINT64> systemCopyBytes{0ull};
    std::atomic<UINT64> bufRejProxy{0ull};
    std::atomic<UINT64> bufRejGpuWr{0ull};
    std::atomic<UINT64> bufRejDesc{0ull};
    std::atomic<UINT64> bufRejCpuBnd{0ull};
    std::atomic<UINT64> bufRejCpuAcc{0ull};
    std::atomic<UINT64> bufRejStage{0ull};
    std::atomic<UINT64> texPlacedRejProxy{0ull};
    std::atomic<UINT64> texPlacedRejGpuWr{0ull};
    std::atomic<UINT64> texPlacedRejDesc{0ull};
    std::atomic<UINT64> texPlacedRejCpuBnd{0ull};
    std::atomic<UINT64> texPlacedRejCpuAcc{0ull};
    std::atomic<UINT64> texPlacedRejStage{0ull};
};

UmaCopySyncTelemetry g_umaCopySyncTelemetry{};

struct OpenListOptTelemetry {
    std::atomic<UINT64> keptOpen{0ull};
    std::atomic<UINT64> resetSkips{0ull};
    std::atomic<UINT64> closedByMismatch{0ull};
    std::atomic<UINT64> closedByExec{0ull};
    std::atomic<UINT64> closedByDestroy{0ull};
};

OpenListOptTelemetry g_openListOptTelemetry{};

bool ReadEnvBoolDefaultTrueUncached(const wchar_t* name) noexcept
{
    const DWORD lastError = GetLastError();
    wchar_t buf[16]{};
    const DWORD len = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    SetLastError(lastError);
    if (len == 0u || len >= std::size(buf)) {
        return true;
    }
    return !(len == 1u && buf[0] == L'0');
}

bool IsKeepNewCmdListOpenEnabled() noexcept
{
    // Default ON: CreateCommandList, CreateCommandListX, Reset, Allocator::Reset,
    // ExecuteCommandLists, and Destroy all close any deferred-open list registered
    // on the same allocator before opening or resetting another list on it.
    auto readDefaultTrue = []() noexcept -> bool {
        wchar_t buf[16]{};
        const DWORD n = GetEnvironmentVariableW(L"PC_COMPAT_KEEP_NEW_CMDLIST_OPEN", buf, 16u);
        if (n == 0u || n >= 16u) {
            return true;
        }
        return !(n == 1u && buf[0] == L'0');
    };
    if (ShouldBypassEnvVarCache()) {
        return readDefaultTrue();
    }
    static const bool s_enabled = readDefaultTrue();
    return s_enabled;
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

UINT64 QueryPerfNow() noexcept
{
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart > 0 ? static_cast<UINT64>(now.QuadPart) : 0ull;
}

struct SrwExclusiveGuard {
    SRWLOCK* lock = nullptr;
    explicit SrwExclusiveGuard(SRWLOCK& l) noexcept : lock(&l) { AcquireSRWLockExclusive(lock); }
    ~SrwExclusiveGuard() noexcept { if (lock) { ReleaseSRWLockExclusive(lock); } }
    SrwExclusiveGuard(const SrwExclusiveGuard&) = delete;
    SrwExclusiveGuard& operator=(const SrwExclusiveGuard&) = delete;
};

struct SrwSharedGuard {
    SRWLOCK* lock = nullptr;
    explicit SrwSharedGuard(SRWLOCK& l) noexcept : lock(&l) { AcquireSRWLockShared(lock); }
    ~SrwSharedGuard() noexcept { if (lock) { ReleaseSRWLockShared(lock); } }
    SrwSharedGuard(const SrwSharedGuard&) = delete;
    SrwSharedGuard& operator=(const SrwSharedGuard&) = delete;
};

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

__declspec(noinline) bool SehMemmove(void* dst, const void* src, SIZE_T bytes) noexcept
{
    __try {
        std::memmove(dst, src, bytes);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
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

std::wstring GetTelemetryFilePath() noexcept
{
    if (ShouldBypassEnvVarCache()) {
        return ReadTelemetryFilePathUncached();
    }
    static const std::wstring s_path = ReadTelemetryFilePathUncached();
    return s_path;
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

inline bool IsPhaseProfileEnabledFast() noexcept
{
    if (ShouldBypassEnvVarCache()) {
        return Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE");
    }
    static const bool s_enabled = Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE");
    return s_enabled;
}

inline bool IsTraceListIdentityEnabledFast() noexcept
{
    if (ShouldBypassEnvVarCache()) {
        return Enabled(L"PC_COMPAT_D3D12_TRACE_LIST_IDENTITY");
    }
    static const bool s_enabled = Enabled(L"PC_COMPAT_D3D12_TRACE_LIST_IDENTITY");
    return s_enabled;
}

// Suppress hot-path OutputDebugStringA whenever PC_COMPAT_TRACE=0 or
// PC_COMPAT_TELEMETRY_FILE is enabled (in-process low-overhead telemetry mode).
bool ShouldEmitHotDebugTrace() noexcept
{
    return pc_compat::TraceEnabled() && !TelemetryFileEnabled();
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
                    "arenaUploads=%llu dwordsMerged=%llu openedWr=%llu unreg=%llu\n",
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
                    static_cast<unsigned long long>(sm.titleBuffersUnregistered)));
            }
            {
                const auto amb = pc_compat::ScarlettTranslatedAmbientPass::SnapshotGlobalTelemetry();
                appendFmt(std::snprintf(
                    line, sizeof(line),
                    "[pc_compat][ambient_fallback_telemetry] radiance=%llu resolve=%llu air=%llu active=%u\n",
                    static_cast<unsigned long long>(amb.radiance),
                    static_cast<unsigned long long>(amb.resolve),
                    static_cast<unsigned long long>(amb.air),
                    amb.active ? 1u : 0u));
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
                if (auto bridge = LockTelemetryDescriptorBridge()) {
                    const auto ms = bridge->GetCpuMirrorStats();
                    appendFmt(std::snprintf(line, sizeof(line),
                        "[pc_compat][cpu_mirror_telemetry] tableSyncs=%llu cbv=%llu srv=%llu uav=%llu "
                        "lazy=%llu null=%llu bindlessPages=%llu bindlessSlots=%llu ww=%llu "
                        "resOom=%llu resInv=%llu resDir=%llu resDyn=%llu "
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
                        static_cast<unsigned long long>(ms.bindlessSweepOverflow),
                        static_cast<unsigned long long>(ms.bindlessSweepFrame),
                        static_cast<unsigned long long>(ms.bindlessSweepZero),
                        static_cast<unsigned long long>(ms.bindlessIncDrains)));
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

constexpr uint32_t kDirtyGraphicsRootC32 = 1u << 0u;
constexpr uint32_t kDirtyCompute         = 1u << 1u;
constexpr uint32_t kDirtyGraphicsRec     = 1u << 2u;
constexpr uint32_t kDirtyClearAttach     = 1u << 4u;
constexpr uint32_t kDirtyIa              = 1u << 5u;
constexpr uint32_t kDirtyTimestamps      = 1u << 6u;
constexpr uint32_t kDirtyDescHeaps       = 1u << 7u;
constexpr uint32_t kDirtyDrawOrIndirect  = 1u << 8u;
constexpr uint32_t kDirtyTransfers       = 1u << 9u;
constexpr uint32_t kDirtyFrameWrites     = 1u << 10u;
constexpr uint32_t kDirtyScratchArena    = 1u << 11u;
constexpr uint32_t kDirtyClearRes        = 1u << 12u;

struct CommandListCoreSideState {
    static constexpr uint32_t kMaxPendingBarriers = 64u;
    static constexpr uint32_t kVerifiedResCap = 64u;
    static constexpr uint32_t kVerifiedHeapCap = 8u;

    struct VerifiedClearHeap {
        ID3D12DescriptorHeap* heap = nullptr;
        D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        UINT numDescriptors = 0u;
        SIZE_T cpuStart = 0u;
    };

    struct VerifiedResourceMeta {
        bool hasDesc = false;
        bool retainedInTransfer = false;
        bool retainedInClear = false;
        uint8_t clearRestoreCommon = 0u;  // 0=unknown, 1=no, 2=yes
        uint8_t isBuffer = 0u;            // 0=unknown, 1=texture/other, 2=buffer
        uint8_t heapTransitionClass = 0u; // 0=unknown, 1=DEFAULT/CUSTOM, 2=UPLOAD/READBACK, 3=reserved/other
        D3D12_RESOURCE_DESC desc{};
    };

    std::array<D3D12_RESOURCE_BARRIER, kMaxPendingBarriers> pendingBarriers{};
    uint32_t pendingBarrierCount = 0u;
    bool pendingRegistered = false;
    uint32_t dirtyFlags = 0u;
    std::vector<pc_compat::PlacedBufferReadback> placedBufferReadbacks;
    std::vector<ComPtr<ID3D12QueryHeap>> retainedQueryHeaps;
    std::vector<ComPtr<IUnknown>> retainedClearLeases;
    std::vector<ScarlettRecordedValueWait> recordedValueWaits;
    std::vector<ScarlettRecordedValueWrite> recordedValueWrites;
    bool hasListType = false;
    D3D12_COMMAND_LIST_TYPE listType = D3D12_COMMAND_LIST_TYPE_DIRECT;
    UINT cachedRtvStride = 0u;
    UINT cachedDsvStride = 0u;
    bool queriedList5 = false;
    ComPtr<ID3D12GraphicsCommandList5> list5;
    struct CmdListGpuActivePool* cachedActiveQueryPool = nullptr;
    struct CmdListGpuActivePool* activeQueryPool = nullptr;
    uint32_t activeQuerySlot = UINT32_MAX;
    bool activeQueryResolved = false;
    bool activeQueryInitialized = false;
    SRWLOCK deferredOpenTokenLock = SRWLOCK_INIT;
    std::shared_ptr<pc_compat::ScarlettDeferredOpenToken> deferredOpenToken;

    void SetDeferredOpenToken(std::shared_ptr<pc_compat::ScarlettDeferredOpenToken> token) noexcept
    {
        AcquireSRWLockExclusive(&deferredOpenTokenLock);
        deferredOpenToken = std::move(token);
        ReleaseSRWLockExclusive(&deferredOpenTokenLock);
    }

    std::shared_ptr<pc_compat::ScarlettDeferredOpenToken> TakeDeferredOpenToken() noexcept
    {
        AcquireSRWLockExclusive(&deferredOpenTokenLock);
        auto token = std::move(deferredOpenToken);
        ReleaseSRWLockExclusive(&deferredOpenTokenLock);
        return token;
    }
    char firstFailureOp[48]{};
    UINT firstFailureSlot = 0u;
    UINT_PTR firstFailureRva = 0u;
    HRESULT firstFailureHr = S_OK;

    std::array<ID3D12Resource*, kVerifiedResCap> verifiedResPtrs{};
    std::array<VerifiedResourceMeta, kVerifiedResCap> verifiedResMeta{};
    uint32_t verifiedResCount = 0u;
    uint32_t verifiedResCursor = 0u;

    std::array<VerifiedClearHeap, kVerifiedHeapCap> verifiedClearHeaps{};
    uint32_t verifiedHeapCount = 0u;
    uint32_t verifiedHeapCursor = 0u;

    int FindVerifiedResourceIndex(ID3D12Resource* res) const noexcept
    {
        for (uint32_t i = 0u; i < verifiedResCount; ++i) {
            if (verifiedResPtrs[i] == res) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    VerifiedResourceMeta* FindVerifiedResource(ID3D12Resource* res) noexcept
    {
        for (uint32_t i = 0u; i < verifiedResCount; ++i) {
            if (verifiedResPtrs[i] == res) {
                return &verifiedResMeta[i];
            }
        }
        return nullptr;
    }

    bool IsResourceVerified(ID3D12Resource* res) noexcept
    {
        return FindVerifiedResourceIndex(res) >= 0;
    }

    VerifiedResourceMeta* RecordVerifiedResource(
        ID3D12Resource* res, const D3D12_RESOURCE_DESC* optDesc = nullptr,
        bool retainedInTransfer = false) noexcept
    {
        if (!res) {
            return nullptr;
        }
        if (auto* existing = FindVerifiedResource(res)) {
            if (optDesc && !existing->hasDesc) {
                existing->desc = *optDesc;
                existing->hasDesc = true;
                existing->isBuffer = (optDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) ? 2u : 1u;
            }
            if (retainedInTransfer) {
                existing->retainedInTransfer = true;
            }
            return existing;
        }
        verifiedResPtrs[verifiedResCursor] = res;
        auto& slot = verifiedResMeta[verifiedResCursor];
        slot.retainedInTransfer = retainedInTransfer;
        slot.retainedInClear = false;
        slot.clearRestoreCommon = 0u;
        slot.heapTransitionClass = 0u;
        if (optDesc) {
            slot.desc = *optDesc;
            slot.hasDesc = true;
            slot.isBuffer = (optDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) ? 2u : 1u;
        } else {
            slot.hasDesc = false;
            slot.isBuffer = 0u;
        }
        verifiedResCursor = (verifiedResCursor + 1u) & (kVerifiedResCap - 1u);
        if (verifiedResCount < kVerifiedResCap) {
            ++verifiedResCount;
        }
        return &slot;
    }

    const VerifiedClearHeap* FindVerifiedHeap(
        ID3D12DescriptorHeap* heap, D3D12_DESCRIPTOR_HEAP_TYPE type) const noexcept
    {
        for (uint32_t i = 0u; i < verifiedHeapCount; ++i) {
            if (verifiedClearHeaps[i].heap == heap && verifiedClearHeaps[i].type == type) {
                return &verifiedClearHeaps[i];
            }
        }
        return nullptr;
    }

    void RecordVerifiedHeap(
        ID3D12DescriptorHeap* heap, D3D12_DESCRIPTOR_HEAP_TYPE type,
        UINT numDescriptors, SIZE_T cpuStart) noexcept
    {
        if (!heap) {
            return;
        }
        verifiedClearHeaps[verifiedHeapCursor] = VerifiedClearHeap{heap, type, numDescriptors, cpuStart};
        verifiedHeapCursor = (verifiedHeapCursor + 1u) & (kVerifiedHeapCap - 1u);
        if (verifiedHeapCount < kVerifiedHeapCap) {
            ++verifiedHeapCount;
        }
    }

    void ClearPerResetCaches() noexcept
    {
        if (verifiedResCount > 0u) {
            verifiedResCount = 0u;
            verifiedResCursor = 0u;
        }
        if (verifiedHeapCount > 0u) {
            verifiedHeapCount = 0u;
            verifiedHeapCursor = 0u;
        }
    }

    void ClearFirstFailure() noexcept
    {
        firstFailureOp[0] = '\0';
        firstFailureSlot = 0u;
        firstFailureRva = 0u;
        firstFailureHr = S_OK;
    }
};

struct CmdListGpuActivePool {
    static constexpr uint32_t kMaxSlots = 4096u;

    ID3D12Device* deviceKey = nullptr;
    ComPtr<ID3D12QueryHeap> queryHeap;
    ComPtr<ID3D12Resource> readback;
    const unsigned char* mappedReadback = nullptr;
    UINT64 frequencyHz = 0ull;
    std::atomic<uint32_t> nextSlot{0u};
    bool failed = false;

    uint32_t AllocateSlot() noexcept
    {
        return nextSlot.fetch_add(1u, std::memory_order_relaxed) & (kMaxSlots - 1u);
    }
};

SRWLOCK g_cmdListGpuActivePoolLock = SRWLOCK_INIT;
std::vector<std::unique_ptr<CmdListGpuActivePool>> g_cmdListGpuActivePools;
std::atomic<bool> g_cmdListGpuActiveShuttingDown{false};

CmdListGpuActivePool* GetOrCreateCmdListGpuActivePool(ScarlettCommandList* self) noexcept
{
    if (!self || !self->desktop || g_cmdListGpuActiveShuttingDown.load(std::memory_order_acquire)) {
        return nullptr;
    }
    ID3D12Device* dev = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> devHolder;
    if (!dev) {
        if (FAILED(self->desktop->GetDevice(IID_PPV_ARGS(devHolder.GetAddressOf())))) {
            return nullptr;
        }
        dev = devHolder.Get();
    }
    if (!dev) {
        return nullptr;
    }
    {
        SrwSharedGuard lock(g_cmdListGpuActivePoolLock);
        for (const auto& p : g_cmdListGpuActivePools) {
            if (p && p->deviceKey == dev) {
                return p.get();
            }
        }
    }
    SrwExclusiveGuard lock(g_cmdListGpuActivePoolLock);
    for (const auto& p : g_cmdListGpuActivePools) {
        if (p && p->deviceKey == dev) {
            return p.get();
        }
    }
    auto pool = std::make_unique<CmdListGpuActivePool>();
    pool->deviceKey = dev;
    UINT64 freqHz = pc_compat::GetScarlettGpuTimestampProfile().gpuFrequencyHz.load(std::memory_order_relaxed);
    if (freqHz == 0ull) {
        const D3D12_COMMAND_QUEUE_DESC qDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        ComPtr<ID3D12CommandQueue> tempQueue;
        if (SUCCEEDED(dev->CreateCommandQueue(&qDesc, IID_PPV_ARGS(tempQueue.GetAddressOf()))) && tempQueue) {
            static_cast<void>(tempQueue->GetTimestampFrequency(&freqHz));
        }
    }
    if (freqHz == 0ull) {
        pool->failed = true;
    } else {
        const UINT queryCount = CmdListGpuActivePool::kMaxSlots * 2u;
        const D3D12_QUERY_HEAP_DESC qhDesc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, queryCount, 0u};
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = static_cast<UINT64>(queryCount) * sizeof(UINT64);
        rbDesc.Height = 1u;
        rbDesc.DepthOrArraySize = 1u;
        rbDesc.MipLevels = 1u;
        rbDesc.Format = DXGI_FORMAT_UNKNOWN;
        rbDesc.SampleDesc = {1u, 0u};
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const D3D12_HEAP_PROPERTIES rbHeap{
            D3D12_HEAP_TYPE_READBACK,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN,
            1u,
            1u,
        };
        if (FAILED(dev->CreateQueryHeap(&qhDesc, IID_PPV_ARGS(pool->queryHeap.GetAddressOf()))) ||
            FAILED(dev->CreateCommittedResource(
                &rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(pool->readback.GetAddressOf())))) {
            pool->queryHeap.Reset();
            pool->readback.Reset();
            pool->failed = true;
        } else {
            const D3D12_RANGE readRange{0u, static_cast<SIZE_T>(rbDesc.Width)};
            void* mapped = nullptr;
            if (FAILED(pool->readback->Map(0u, &readRange, &mapped)) || !mapped) {
                pool->queryHeap.Reset();
                pool->readback.Reset();
                pool->failed = true;
            } else {
                pool->mappedReadback = static_cast<const unsigned char*>(mapped);
                pool->frequencyHz = freqHz;
            }
        }
    }
    CmdListGpuActivePool* raw = pool.get();
    g_cmdListGpuActivePools.push_back(std::move(pool));
    return raw;
}

void DetachCmdListGpuActivePoolsOnExit() noexcept
{
    g_cmdListGpuActiveShuttingDown.store(true, std::memory_order_release);
    SrwExclusiveGuard lock(g_cmdListGpuActivePoolLock);
    for (auto& p : g_cmdListGpuActivePools) {
        if (!p) {
            continue;
        }
        p->failed = true;
        p->mappedReadback = nullptr;
        static_cast<void>(p->readback.Detach());
        static_cast<void>(p->queryHeap.Detach());
    }
}

std::atomic<uint32_t> g_listsWithPendingBarriers{0u};
std::atomic<uint64_t> g_sideStateDestroyEpoch{1ull};

struct SideStateShard {
    using MapType = std::unordered_map<const ScarlettCommandList*, std::unique_ptr<CommandListCoreSideState>>;
    SRWLOCK lock = SRWLOCK_INIT;
    MapType map;
    static constexpr size_t kBodyBytes = sizeof(SRWLOCK) + sizeof(MapType);
    static constexpr size_t kPadBytes = (64u - (kBodyBytes % 64u)) % 64u;
    std::byte pad_[kPadBytes ? kPadBytes : 64u]{};
};
static_assert((sizeof(SideStateShard) % 64u) == 0u);

constexpr size_t kSideStateShardCount = 64u;

SideStateShard& GetSideStateShard(const ScarlettCommandList* list) noexcept
{
    alignas(64) static std::array<SideStateShard, kSideStateShardCount> s_shards{};
    const uintptr_t bits = reinterpret_cast<uintptr_t>(list);
    const size_t idx = static_cast<size_t>((bits * 11400714819323198485ull) >> 58u);
    return s_shards[idx];
}

struct SideStateTlsCache {
    static constexpr size_t kSlots = 64u;
    struct Entry {
        const ScarlettCommandList* key = nullptr;
        CommandListCoreSideState* state = nullptr;
        uint64_t epoch = 0ull;
    };
    const ScarlettCommandList* lastKey = nullptr;
    CommandListCoreSideState* lastState = nullptr;
    uint64_t lastEpoch = 0ull;
    std::array<Entry, kSlots> entries{};

    static size_t SlotIndex(const ScarlettCommandList* list) noexcept
    {
        const uintptr_t bits = reinterpret_cast<uintptr_t>(list);
        return static_cast<size_t>((bits * 11400714819323198485ull) >> 58u);
    }

    inline CommandListCoreSideState* Lookup(const ScarlettCommandList* list, uint64_t curEpoch) noexcept
    {
        if (lastKey == list && lastEpoch == curEpoch) {
            return lastState;
        }
        const Entry& slot = entries[SlotIndex(list)];
        if (slot.key == list && slot.epoch == curEpoch) {
            lastKey = list;
            lastState = slot.state;
            lastEpoch = curEpoch;
            return slot.state;
        }
        return nullptr;
    }

    inline void Insert(const ScarlettCommandList* list, CommandListCoreSideState* state, uint64_t curEpoch) noexcept
    {
        entries[SlotIndex(list)] = Entry{list, state, curEpoch};
        lastKey = list;
        lastState = state;
        lastEpoch = curEpoch;
    }
};

SideStateTlsCache& GetSideStateTls() noexcept
{
    thread_local SideStateTlsCache tlCache{};
    return tlCache;
}

CommandListCoreSideState* FindSideState(const ScarlettCommandList* list) noexcept
{
    if (!list) {
        return nullptr;
    }
    const uint64_t epoch = g_sideStateDestroyEpoch.load(std::memory_order_acquire);
    auto& tls = GetSideStateTls();
    if (auto* cached = tls.Lookup(list, epoch)) {
        return cached;
    }
    auto& shard = GetSideStateShard(list);
    CommandListCoreSideState* found = nullptr;
    {
        SrwSharedGuard lock(shard.lock);
        const auto it = shard.map.find(list);
        if (it != shard.map.end()) {
            found = it->second.get();
        }
    }
    if (found) {
        tls.Insert(list, found, epoch);
    }
    return found;
}

CommandListCoreSideState* GetOrCreateSideState(const ScarlettCommandList* list) noexcept
{
    if (!list) {
        return nullptr;
    }
    const uint64_t epoch = g_sideStateDestroyEpoch.load(std::memory_order_acquire);
    auto& tls = GetSideStateTls();
    if (auto* cached = tls.Lookup(list, epoch)) {
        return cached;
    }
    auto& shard = GetSideStateShard(list);
    CommandListCoreSideState* result = nullptr;
    {
        SrwSharedGuard lock(shard.lock);
        const auto it = shard.map.find(list);
        if (it != shard.map.end()) {
            result = it->second.get();
        }
    }
    if (!result) {
        try {
            auto created = std::make_unique<CommandListCoreSideState>();
            SrwExclusiveGuard lock(shard.lock);
            auto& slot = shard.map[list];
            if (!slot) {
                slot = std::move(created);
            }
            result = slot.get();
        } catch (...) {
            return nullptr;
        }
    }
    if (result) {
        tls.Insert(list, result, epoch);
    }
    return result;
}

void DestroySideState(const ScarlettCommandList* list) noexcept
{
    if (!list) {
        return;
    }
    auto& shard = GetSideStateShard(list);
    std::unique_ptr<CommandListCoreSideState> removed;
    {
        SrwExclusiveGuard lock(shard.lock);
        const auto it = shard.map.find(list);
        if (it != shard.map.end()) {
            removed = std::move(it->second);
            shard.map.erase(it);
        }
    }
    if (removed) {
        if (auto token = removed->TakeDeferredOpenToken()) {
            if (token->CloseIfStillOpen()) {
                g_openListOptTelemetry.closedByDestroy.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (removed->pendingRegistered) {
            g_listsWithPendingBarriers.fetch_sub(1u, std::memory_order_relaxed);
            removed->pendingRegistered = false;
            removed->pendingBarrierCount = 0u;
        }
        g_sideStateDestroyEpoch.fetch_add(1ull, std::memory_order_acq_rel);
    }
}

inline void MarkListDirty(const ScarlettCommandList* list, uint32_t bits) noexcept
{
    if (auto* side = GetOrCreateSideState(list)) {
        if ((side->dirtyFlags & bits) != bits) {
            side->dirtyFlags |= bits;
        }
    }
}

void FlushPendingBarriersLocked(ScarlettCommandList* self, CommandListCoreSideState& side) noexcept;

inline void PrepareWorkAndMarkDirty(ScarlettCommandList* self, uint32_t bits) noexcept
{
    if (!self) {
        return;
    }
    if (auto* side = GetOrCreateSideState(self)) {
        if (side->pendingBarrierCount > 0u) {
            FlushPendingBarriersLocked(self, *side);
        }
        if ((side->dirtyFlags & bits) != bits) {
            side->dirtyFlags |= bits;
        }
    }
}

inline D3D12_COMMAND_LIST_TYPE GetCachedListType(ScarlettCommandList* self) noexcept
{
    if (!self || !self->desktop) {
        return D3D12_COMMAND_LIST_TYPE_DIRECT;
    }
    if (auto* side = GetOrCreateSideState(self)) {
        if (!side->hasListType) {
            side->listType = self->desktop->GetType();
            side->hasListType = true;
        }
        return side->listType;
    }
    return self->desktop->GetType();
}

inline D3D12_COMMAND_LIST_TYPE GetCachedListTypeFromSide(
    ScarlettCommandList* self, CommandListCoreSideState& side) noexcept
{
    if (!side.hasListType && self && self->desktop) {
        side.listType = self->desktop->GetType();
        side.hasListType = true;
    }
    return side.listType;
}

void FlushPendingBarriersLocked(ScarlettCommandList* self, CommandListCoreSideState& side) noexcept
{
    const uint32_t count = side.pendingBarrierCount;
    if (count == 0u) {
        if (side.pendingRegistered) {
            side.pendingRegistered = false;
            g_listsWithPendingBarriers.fetch_sub(1u, std::memory_order_relaxed);
        }
        return;
    }
    side.pendingBarrierCount = 0u;
    if (side.pendingRegistered) {
        side.pendingRegistered = false;
        g_listsWithPendingBarriers.fetch_sub(1u, std::memory_order_relaxed);
    }
    if (self && self->desktop && !self->closed && SUCCEEDED(self->recordingStatus)) {
        self->desktop->ResourceBarrier(count, side.pendingBarriers.data());
    }
}

inline void FlushPendingBarriersIfAny(ScarlettCommandList* self) noexcept
{
    if (g_listsWithPendingBarriers.load(std::memory_order_relaxed) == 0u || !self) {
        return;
    }
    if (auto* side = FindSideState(self)) {
        if (side->pendingBarrierCount > 0u) {
            FlushPendingBarriersLocked(self, *side);
        }
    }
}

void FlushAndUnregisterPendingBarriersIfAny(ScarlettCommandList* self) noexcept
{
    if (g_listsWithPendingBarriers.load(std::memory_order_relaxed) == 0u || !self) {
        return;
    }
    if (auto* side = FindSideState(self)) {
        if (side->pendingBarrierCount > 0u) {
            FlushPendingBarriersLocked(self, *side);
        }
        if (side->pendingRegistered) {
            side->pendingRegistered = false;
            g_listsWithPendingBarriers.fetch_sub(1u, std::memory_order_relaxed);
        }
    }
}

void ClearPendingBarriersDiscard(CommandListCoreSideState* side) noexcept
{
    if (side) {
        side->pendingBarrierCount = 0u;
        if (side->pendingRegistered) {
            side->pendingRegistered = false;
            g_listsWithPendingBarriers.fetch_sub(1u, std::memory_order_relaxed);
        }
    }
}

bool BarrierTouchesResource(const D3D12_RESOURCE_BARRIER& b, ID3D12Resource* res) noexcept
{
    switch (b.Type) {
    case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
        return b.Transition.pResource == res;
    case D3D12_RESOURCE_BARRIER_TYPE_UAV:
        return b.UAV.pResource == nullptr || b.UAV.pResource == res;
    case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
        return b.Aliasing.pResourceBefore == nullptr || b.Aliasing.pResourceAfter == nullptr ||
               b.Aliasing.pResourceBefore == res || b.Aliasing.pResourceAfter == res;
    default:
        return true;
    }
}

void AppendPendingBarrierUnchecked(CommandListCoreSideState& side, const D3D12_RESOURCE_BARRIER& barrier) noexcept
{
    if (!side.pendingRegistered) {
        side.pendingRegistered = true;
        g_listsWithPendingBarriers.fetch_add(1u, std::memory_order_relaxed);
    }
    side.pendingBarriers[side.pendingBarrierCount++] = barrier;
}

constexpr uint32_t kValidDesktopDirectResourceStateMask =
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDEX_BUFFER) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_RENDER_TARGET) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_DEPTH_WRITE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_DEPTH_READ) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_STREAM_OUT) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_DEST) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_RESOLVE_DEST) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_RESOLVE_SOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE);

constexpr uint32_t kValidDesktopVideoResourceStateMask =
    kValidDesktopDirectResourceStateMask |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_DECODE_READ) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_PROCESS_READ) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_ENCODE_READ) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE);

constexpr uint32_t kValidDesktopComputeResourceStateMask =
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_DEST) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);

constexpr uint32_t kValidDesktopCopyResourceStateMask =
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_DEST) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE);

D3D12_RESOURCE_STATES SanitizeDesktopResourceStates(
    D3D12_RESOURCE_STATES raw, D3D12_COMMAND_LIST_TYPE listType) noexcept
{
    uint32_t mask = kValidDesktopDirectResourceStateMask;
    if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
        mask = kValidDesktopCopyResourceStateMask;
    } else if (listType == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        mask = kValidDesktopComputeResourceStateMask;
    } else if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
               listType != D3D12_COMMAND_LIST_TYPE_BUNDLE) {
        mask = kValidDesktopVideoResourceStateMask;
    }
    return static_cast<D3D12_RESOURCE_STATES>(static_cast<uint32_t>(raw) & mask);
}

D3D12_RESOURCE_BARRIER_FLAGS SanitizeDesktopBarrierFlags(
    D3D12_RESOURCE_BARRIER_TYPE type, D3D12_RESOURCE_BARRIER_FLAGS rawFlags) noexcept
{
    if (type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
        return D3D12_RESOURCE_BARRIER_FLAG_NONE;
    }
    constexpr uint32_t kValidSplitMask =
        static_cast<uint32_t>(D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) |
        static_cast<uint32_t>(D3D12_RESOURCE_BARRIER_FLAG_END_ONLY);
    const uint32_t masked = static_cast<uint32_t>(rawFlags) & kValidSplitMask;
    if (masked == kValidSplitMask) {
        return D3D12_RESOURCE_BARRIER_FLAG_NONE;
    }
    return static_cast<D3D12_RESOURCE_BARRIER_FLAGS>(masked);
}

uint8_t QueryHeapTransitionClassCached(
    ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    if (!resource) {
        return 3u;
    }
    auto* const meta = side ? side->FindVerifiedResource(resource) : nullptr;
    if (meta && meta->heapTransitionClass != 0u) {
        return meta->heapTransitionClass;
    }
    D3D12_HEAP_PROPERTIES heapProps{};
    uint8_t cls = 3u;
    if (SUCCEEDED(resource->GetHeapProperties(&heapProps, nullptr))) {
        cls = (heapProps.Type == D3D12_HEAP_TYPE_UPLOAD ||
               heapProps.Type == D3D12_HEAP_TYPE_READBACK) ? 2u : 1u;
    }
    if (meta) {
        meta->heapTransitionClass = cls;
    }
    return cls;
}

bool IsUploadOrReadbackHeapResource(
    ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    return QueryHeapTransitionClassCached(resource, side) == 2u;
}

void EnqueueNativeBarrier(
    ScarlettCommandList* self,
    CommandListCoreSideState& side,
    const D3D12_RESOURCE_BARRIER& barrier) noexcept
{
    if (self) {
        if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            self->NotifyIndirectClampBarrierOrWrite(barrier.Transition.pResource);
        } else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            self->NotifyIndirectClampBarrierOrWrite(barrier.UAV.pResource);
        } else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            self->NotifyIndirectClampBarrierOrWrite(nullptr);
        }
    }
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListTypeFromSide(self, side);
    D3D12_RESOURCE_BARRIER sanitized = barrier;
    sanitized.Flags = SanitizeDesktopBarrierFlags(sanitized.Type, sanitized.Flags);
    if (sanitized.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
        ID3D12Resource* const res = sanitized.Transition.pResource;
        if (!res || IsUploadOrReadbackHeapResource(res, &side)) {
            return;
        }
        sanitized.Transition.StateBefore = SanitizeDesktopResourceStates(sanitized.Transition.StateBefore, listType);
        sanitized.Transition.StateAfter = SanitizeDesktopResourceStates(sanitized.Transition.StateAfter, listType);
        if (sanitized.Transition.StateBefore == sanitized.Transition.StateAfter) {
            return;
        }
        for (uint32_t i = side.pendingBarrierCount; i > 0u; --i) {
            auto& existing = side.pendingBarriers[i - 1u];
            if (!BarrierTouchesResource(existing, res)) {
                continue;
            }
            if (existing.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                existing.Transition.pResource == res &&
                existing.Transition.Subresource == sanitized.Transition.Subresource) {
                if (existing.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE &&
                    sanitized.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE) {
                    if (existing.Transition.StateAfter == sanitized.Transition.StateBefore) {
                        if (existing.Transition.StateBefore == sanitized.Transition.StateAfter) {
                            // Exact inverse transitions (A -> B then B -> A) with no intervening work cancel out.
                            for (uint32_t j = i - 1u; j + 1u < side.pendingBarrierCount; ++j) {
                                side.pendingBarriers[j] = side.pendingBarriers[j + 1u];
                            }
                            --side.pendingBarrierCount;
                            if (side.pendingBarrierCount == 0u && side.pendingRegistered) {
                                side.pendingRegistered = false;
                                g_listsWithPendingBarriers.fetch_sub(1u, std::memory_order_relaxed);
                            }
                        } else {
                            // Chain transitions (A -> B then B -> C) into a single A -> C transition.
                            existing.Transition.StateAfter = sanitized.Transition.StateAfter;
                        }
                        return;
                    }
                    if (existing.Transition.StateBefore == sanitized.Transition.StateBefore &&
                        existing.Transition.StateAfter == sanitized.Transition.StateAfter) {
                        // Exact duplicate transition on the same subresource before flush.
                        return;
                    }
                } else if (existing.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY &&
                           sanitized.Flags == D3D12_RESOURCE_BARRIER_FLAG_END_ONLY &&
                           existing.Transition.StateBefore == sanitized.Transition.StateBefore &&
                           existing.Transition.StateAfter == sanitized.Transition.StateAfter) {
                    // Split begin+end on the same command list with no intervening work collapses to NONE.
                    existing.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                    return;
                }
            }
            // Same resource conflict (different subresource, split flags, non-chaining state,
            // or intervening UAV/Aliasing barrier): flush existing batch to preserve exact D3D12 order.
            FlushPendingBarriersLocked(self, side);
            break;
        }
        if (side.pendingBarrierCount >= CommandListCoreSideState::kMaxPendingBarriers) {
            FlushPendingBarriersLocked(self, side);
        }
        AppendPendingBarrierUnchecked(side, sanitized);
        return;
    }

    if (sanitized.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
        if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
            return;
        }
        ID3D12Resource* const res = sanitized.UAV.pResource;
        if (res != nullptr && IsUploadOrReadbackHeapResource(res, &side)) {
            return;
        }
        if (res == nullptr) {
            if (side.pendingBarrierCount > 0u) {
                const auto& last = side.pendingBarriers[side.pendingBarrierCount - 1u];
                if (last.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && last.UAV.pResource == nullptr) {
                    return;
                }
                // Flush prior non-UAV barriers so transitions take effect before a global UAV barrier.
                bool anyNonUav = false;
                for (uint32_t i = 0u; i < side.pendingBarrierCount; ++i) {
                    if (side.pendingBarriers[i].Type != D3D12_RESOURCE_BARRIER_TYPE_UAV) {
                        anyNonUav = true;
                        break;
                    }
                }
                if (anyNonUav) {
                    FlushPendingBarriersLocked(self, side);
                } else {
                    // All pending barriers are per-resource UAVs; a single global UAV barrier subsumes them.
                    side.pendingBarrierCount = 0u;
                }
            }
        } else {
            for (uint32_t i = side.pendingBarrierCount; i > 0u; --i) {
                const auto& existing = side.pendingBarriers[i - 1u];
                if (existing.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV &&
                    (existing.UAV.pResource == res || existing.UAV.pResource == nullptr)) {
                    return; // Duplicate consecutive UAV barrier with no intervening work.
                }
                if (BarrierTouchesResource(existing, res)) {
                    FlushPendingBarriersLocked(self, side);
                    break;
                }
            }
        }
        if (side.pendingBarrierCount >= CommandListCoreSideState::kMaxPendingBarriers) {
            FlushPendingBarriersLocked(self, side);
        }
        AppendPendingBarrierUnchecked(side, sanitized);
        return;
    }

    // Aliasing barrier: flush on any overlap or global aliasing to guarantee exact ordering.
    if (sanitized.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
        ID3D12Resource* const beforeRes = sanitized.Aliasing.pResourceBefore;
        ID3D12Resource* const afterRes = sanitized.Aliasing.pResourceAfter;
        if (side.pendingBarrierCount > 0u) {
            bool conflict = (beforeRes == nullptr || afterRes == nullptr);
            if (!conflict) {
                for (uint32_t i = 0u; i < side.pendingBarrierCount; ++i) {
                    const auto& existing = side.pendingBarriers[i];
                    if (BarrierTouchesResource(existing, beforeRes) ||
                        BarrierTouchesResource(existing, afterRes)) {
                        conflict = true;
                        break;
                    }
                }
            }
            if (conflict) {
                FlushPendingBarriersLocked(self, side);
            }
        }
        if (side.pendingBarrierCount >= CommandListCoreSideState::kMaxPendingBarriers) {
            FlushPendingBarriersLocked(self, side);
        }
        AppendPendingBarrierUnchecked(side, sanitized);
        return;
    }

    FlushPendingBarriersLocked(self, side);
    if (self && self->desktop) {
        self->desktop->ResourceBarrier(1u, &sanitized);
    }
}

bool SameDeviceChildPtr(
    ID3D12Device* expectedDevice,
    ComPtr<IUnknown>& expectedIdentity,
    ID3D12DeviceChild* child) noexcept
{
    if (!expectedDevice || !child) {
        return false;
    }
    ComPtr<ID3D12Device> owner;
    if (FAILED(child->GetDevice(IID_PPV_ARGS(owner.GetAddressOf())))) {
        return false;
    }
    if (owner.Get() == expectedDevice) {
        return true;
    }
    if (!expectedIdentity &&
        FAILED(expectedDevice->QueryInterface(IID_PPV_ARGS(expectedIdentity.GetAddressOf())))) {
        return false;
    }
    ComPtr<IUnknown> ownerIdentity;
    return SUCCEEDED(owner.As(&ownerIdentity)) && ownerIdentity.Get() == expectedIdentity.Get();
}

bool IsRecentlyRetainedResource(
    const std::vector<ComPtr<ID3D12Resource>>& retained,
    ID3D12Resource* native) noexcept
{
    constexpr size_t kWindow = 8u;
    const size_t n = retained.size();
    const size_t start = n > kWindow ? (n - kWindow) : 0u;
    for (size_t i = n; i > start; --i) {
        if (retained[i - 1u].Get() == native) {
            return true;
        }
    }
    return false;
}

enum class BarrierTranslateStatus : uint8_t {
    Keep,
    SkipLazy,
    Error,
};

BarrierTranslateStatus TranslateBarrierResourceFast(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    ID3D12Resource*& resource,
    bool allowNull,
    ID3D12Device*& expectedDevice,
    ComPtr<ID3D12Device>& fetchedListDevice,
    ComPtr<IUnknown>& expectedDeviceIdentity,
    bool trustRecentRetainedDevice,
    HRESULT& outHr) noexcept
{
    outHr = S_OK;
    if (!resource) {
        if (allowNull) {
            return BarrierTranslateStatus::Keep;
        }
        outHr = E_INVALIDARG;
        return BarrierTranslateStatus::Error;
    }
    ID3D12Resource* const unwrapped = pc_compat::ScarlettResource::UnwrapIfMaterialized(resource);
    if (!unwrapped) {
        return BarrierTranslateStatus::SkipLazy;
    }
    auto* const resEntry = side ? side->FindVerifiedResource(unwrapped) : nullptr;
    if (resEntry && resEntry->retainedInTransfer) {
        resource = unwrapped;
        return BarrierTranslateStatus::Keep;
    }
    const bool alreadyRetained = IsRecentlyRetainedResource(self->transferResources, unwrapped);
    if (alreadyRetained && (trustRecentRetainedDevice || resEntry != nullptr)) {
        if (resEntry) {
            resEntry->retainedInTransfer = true;
        }
        resource = unwrapped;
        return BarrierTranslateStatus::Keep;
    }
    if (!resEntry) {
        if (!expectedDevice) {
            if (FAILED(self->desktop->GetDevice(IID_PPV_ARGS(fetchedListDevice.GetAddressOf())))) {
                outHr = E_INVALIDARG;
                return BarrierTranslateStatus::Error;
            }
            expectedDevice = fetchedListDevice.Get();
        }
        if (!SameDeviceChildPtr(expectedDevice, expectedDeviceIdentity, unwrapped)) {
            outHr = E_INVALIDARG;
            return BarrierTranslateStatus::Error;
        }
    }
    if (!alreadyRetained) {
        try {
            self->transferResources.emplace_back(unwrapped);
        } catch (const std::bad_alloc&) {
            outHr = E_OUTOFMEMORY;
            return BarrierTranslateStatus::Error;
        }
    }
    if (side) {
        side->dirtyFlags |= kDirtyTransfers;
        side->RecordVerifiedResource(unwrapped, nullptr, true);
    }
    resource = unwrapped;
    return BarrierTranslateStatus::Keep;
}

template <class Vec>
inline void ClearVectorCapped(Vec& v, size_t maxRetainedCap) noexcept
{
    if (v.data() == nullptr) {
        return;
    }
    if (v.capacity() > maxRetainedCap) {
        Vec{}.swap(v);
    } else if (!v.empty()) {
        v.clear();
    }
}

inline void ResetBoundAttachmentsInPlace(pc_compat::ScarlettBoundAttachments& attachments) noexcept
{
    for (auto& view : attachments.color) {
        if (view.resource || view.heap || view.handle.ptr != 0u) {
            view.resource.Reset();
            view.heap.Reset();
            view.handle.ptr = 0u;
            view.format = DXGI_FORMAT_UNKNOWN;
            view.mipSlice = 0u;
            view.planeSlice = 0u;
            view.dsvFlags = D3D12_DSV_FLAG_NONE;
        }
    }
    if (attachments.depth.resource || attachments.depth.heap || attachments.depth.handle.ptr != 0u) {
        attachments.depth.resource.Reset();
        attachments.depth.heap.Reset();
        attachments.depth.handle.ptr = 0u;
        attachments.depth.format = DXGI_FORMAT_UNKNOWN;
        attachments.depth.mipSlice = 0u;
        attachments.depth.planeSlice = 0u;
        attachments.depth.dsvFlags = D3D12_DSV_FLAG_NONE;
    }
    attachments.count = 0u;
}

inline bool HasAnyVbCloseRefreshNeeded(const ScarlettCommandList* self) noexcept
{
    for (const auto& region : self->vertexBufferStaging.regions) {
        if (region.needsCloseRefresh && region.resource && region.sizeInBytes != 0u) {
            return true;
        }
    }
    return false;
}

__declspec(noinline) HRESULT ValidateClearViewSlow(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    const pc_compat::ScarlettClearView& view,
    D3D12_DESCRIPTOR_HEAP_TYPE type,
    D3D12_RESOURCE_DESC& resourceDesc) noexcept
{
    if (GetCachedListType(self) != D3D12_COMMAND_LIST_TYPE_DIRECT ||
        !view.resource || !view.heap || !view.handle.ptr) {
        return E_INVALIDARG;
    }
    ComPtr<ID3D12Device> fetchedDevice;
    ID3D12Device* expectedDevice = self->cachedDesktopDevice.Get();
    if (!expectedDevice) {
        const HRESULT devHr = self->desktop->GetDevice(IID_PPV_ARGS(fetchedDevice.GetAddressOf()));
        if (FAILED(devHr)) {
            return devHr;
        }
        expectedDevice = fetchedDevice.Get();
    }
    ComPtr<IUnknown> expectedIdentity;

    UINT numDescriptors = 0u;
    SIZE_T cpuStart = 0u;
    const auto* cachedHeap = side ? side->FindVerifiedHeap(view.heap.Get(), type) : nullptr;
    if (cachedHeap) {
        numDescriptors = cachedHeap->numDescriptors;
        cpuStart = cachedHeap->cpuStart;
    } else {
        const auto heapDesc = view.heap->GetDesc();
        if (heapDesc.Type != type || heapDesc.Flags != D3D12_DESCRIPTOR_HEAP_FLAG_NONE) {
            return E_INVALIDARG;
        }
        if (!SameDeviceChildPtr(expectedDevice, expectedIdentity, view.heap.Get())) {
            return E_INVALIDARG;
        }
        numDescriptors = heapDesc.NumDescriptors;
        cpuStart = view.heap->GetCPUDescriptorHandleForHeapStart().ptr;
        if (side) {
            side->RecordVerifiedHeap(view.heap.Get(), type, numDescriptors, cpuStart);
        }
    }

    UINT stride = 0u;
    if (side) {
        UINT& cachedStride = (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
            ? side->cachedRtvStride : side->cachedDsvStride;
        if (cachedStride == 0u) {
            cachedStride = expectedDevice->GetDescriptorHandleIncrementSize(type);
        }
        stride = cachedStride;
    } else {
        stride = expectedDevice->GetDescriptorHandleIncrementSize(type);
    }
    if (!cpuStart || !stride || view.handle.ptr < cpuStart ||
        (view.handle.ptr - cpuStart) % stride != 0u ||
        (view.handle.ptr - cpuStart) / stride >= numDescriptors) {
        return E_INVALIDARG;
    }

    auto* resEntry = side ? side->FindVerifiedResource(view.resource.Get()) : nullptr;
    if (!resEntry) {
        if (!SameDeviceChildPtr(expectedDevice, expectedIdentity, view.resource.Get())) {
            return E_INVALIDARG;
        }
        resourceDesc = view.resource->GetDesc();
        if (side) {
            side->RecordVerifiedResource(view.resource.Get(), &resourceDesc);
        }
    } else if (!resEntry->hasDesc) {
        resourceDesc = view.resource->GetDesc();
        resEntry->desc = resourceDesc;
        resEntry->hasDesc = true;
        resEntry->isBuffer = (resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) ? 2u : 1u;
    } else {
        resourceDesc = resEntry->desc;
    }

    const auto requiredFlag = (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
        ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if ((resourceDesc.Flags & requiredFlag) == 0) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
        if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
            resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            return DXGI_ERROR_UNSUPPORTED;
        }
    } else if (resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        resourceDesc.MipLevels > 0 && view.mipSlice >= resourceDesc.MipLevels) {
        return E_INVALIDARG;
    }
    return S_OK;
}

inline HRESULT ValidateClearViewFast(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    const pc_compat::ScarlettClearView& view,
    D3D12_DESCRIPTOR_HEAP_TYPE type,
    D3D12_RESOURCE_DESC& resourceDesc) noexcept
{
    if (side && side->hasListType && side->listType == D3D12_COMMAND_LIST_TYPE_DIRECT &&
        view.resource && view.heap && view.handle.ptr) {
        const UINT stride = (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
            ? side->cachedRtvStride : side->cachedDsvStride;
        const auto* cachedHeap = side->FindVerifiedHeap(view.heap.Get(), type);
        const auto* cachedRes = side->FindVerifiedResource(view.resource.Get());
        if (stride != 0u && cachedHeap && cachedRes && cachedRes->hasDesc) {
            const SIZE_T cpuStart = cachedHeap->cpuStart;
            if (!cpuStart || view.handle.ptr < cpuStart ||
                (view.handle.ptr - cpuStart) % stride != 0u ||
                (view.handle.ptr - cpuStart) / stride >= cachedHeap->numDescriptors) {
                return E_INVALIDARG;
            }
            resourceDesc = cachedRes->desc;
            const auto requiredFlag = (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
                ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            if ((resourceDesc.Flags & requiredFlag) == 0) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
                if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
                    resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
                    return DXGI_ERROR_UNSUPPORTED;
                }
            } else if (resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
                resourceDesc.MipLevels > 0 && view.mipSlice >= resourceDesc.MipLevels) {
                return E_INVALIDARG;
            }
            return S_OK;
        }
    }
    return ValidateClearViewSlow(self, side, view, type, resourceDesc);
}

bool HasClearRestoreCommonTag(ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    if (!resource) {
        return false;
    }
    auto* const meta = side ? side->FindVerifiedResource(resource) : nullptr;
    if (meta && meta->clearRestoreCommon != 0u) {
        return meta->clearRestoreCommon == 2u;
    }
    UINT tag = 0u;
    UINT size = sizeof(tag);
    const bool marked =
        SUCCEEDED(resource->GetPrivateData(kScarlettClearRestoreCommon, &size, &tag)) &&
        size == sizeof(tag) && tag == 1u;
    if (meta) {
        meta->clearRestoreCommon = marked ? 2u : 1u;
    }
    return marked;
}

bool IsBufferResourceCached(ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    if (!resource) {
        return false;
    }
    auto* const meta = side ? side->FindVerifiedResource(resource) : nullptr;
    if (meta) {
        if (meta->isBuffer != 0u) {
            return meta->isBuffer == 2u;
        }
        if (meta->hasDesc) {
            const bool isBuf = (meta->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
            meta->isBuffer = isBuf ? 2u : 1u;
            return isBuf;
        }
    }
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    const bool isBuf = (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    if (meta) {
        meta->desc = desc;
        meta->hasDesc = true;
        meta->isBuffer = isBuf ? 2u : 1u;
    }
    return isBuf;
}

bool ShouldConvertLegacyTransitionForCommonInvariant(
    CommandListCoreSideState* side,
    ID3D12Resource* unwrapped,
    const D3D12_RESOURCE_BARRIER& barrier) noexcept
{
    if (!TranslatedOnlyModeEnabled() || !ScarlettGraphicsMockEnabled() ||
        barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || !unwrapped) {
        return false;
    }
    // In TranslatedOnlyMode, keep DEFAULT/CUSTOM buffers in COMMON (relying on
    // D3D12 implicit promotion + ExecuteCommandLists decay + UAV ordering) and
    // keep all kScarlettClearRestoreCommon-tagged textures in COMMON across all
    // transition states (COPY/UAV/RESOLVE/INDIRECT/PRESENT/RT/DEPTH/SRV/etc.).
    if (IsBufferResourceCached(unwrapped, side)) {
        return true;
    }
    return HasClearRestoreCommonTag(unwrapped, side);
}

enum class TransitionBarrierAction : uint8_t {
    Forward,
    Skip,
    ConvertToTargetedUav,
    ConvertToGlobalUav,
};

bool ResourceAllowsUavCached(
    ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    if (!resource) {
        return false;
    }
    auto* const meta = side ? side->FindVerifiedResource(resource) : nullptr;
    if (meta && meta->hasDesc) {
        return (meta->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    }
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    if (meta) {
        meta->desc = desc;
        meta->hasDesc = true;
        meta->isBuffer = (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) ? 2u : 1u;
    }
    return (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
}

bool NeedsUavBarrierForCommonInvariantTransition(
    bool isBuffer,
    D3D12_RESOURCE_STATES rawBefore,
    D3D12_RESOURCE_STATES rawAfter) noexcept
{
    if (((rawBefore | rawAfter) & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) != 0) {
        return true;
    }
    constexpr uint32_t kShaderReadStates =
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDEX_BUFFER) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
    if (isBuffer &&
        (rawBefore & D3D12_RESOURCE_STATE_COPY_DEST) != 0 &&
        (static_cast<uint32_t>(rawAfter) & kShaderReadStates) != 0u) {
        return true;
    }
    return false;
}

TransitionBarrierAction ClassifyAndSanitizeTransitionBarrier(
    CommandListCoreSideState* side,
    ID3D12Resource* unwrapped,
    D3D12_COMMAND_LIST_TYPE listType,
    D3D12_RESOURCE_BARRIER& barrier) noexcept
{
    if (!unwrapped || IsUploadOrReadbackHeapResource(unwrapped, side)) {
        return TransitionBarrierAction::Skip;
    }
    const D3D12_RESOURCE_STATES rawBefore = barrier.Transition.StateBefore;
    const D3D12_RESOURCE_STATES rawAfter = barrier.Transition.StateAfter;
    if (rawBefore == rawAfter) {
        return TransitionBarrierAction::Skip;
    }
    barrier.Flags = SanitizeDesktopBarrierFlags(barrier.Type, barrier.Flags);
    if (ShouldConvertLegacyTransitionForCommonInvariant(side, unwrapped, barrier)) {
        const bool isBuf = IsBufferResourceCached(unwrapped, side);
        if (listType == D3D12_COMMAND_LIST_TYPE_COPY ||
            !NeedsUavBarrierForCommonInvariantTransition(isBuf, rawBefore, rawAfter)) {
            return TransitionBarrierAction::Skip;
        }
        return ResourceAllowsUavCached(unwrapped, side)
            ? TransitionBarrierAction::ConvertToTargetedUav
            : TransitionBarrierAction::ConvertToGlobalUav;
    }
    const D3D12_RESOURCE_STATES sanBefore = SanitizeDesktopResourceStates(rawBefore, listType);
    const D3D12_RESOURCE_STATES sanAfter = SanitizeDesktopResourceStates(rawAfter, listType);
    barrier.Transition.StateBefore = sanBefore;
    barrier.Transition.StateAfter = sanAfter;
    if (sanBefore == sanAfter) {
        if ((sanAfter & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) != 0 &&
            listType != D3D12_COMMAND_LIST_TYPE_COPY) {
            return ResourceAllowsUavCached(unwrapped, side)
                ? TransitionBarrierAction::ConvertToTargetedUav
                : TransitionBarrierAction::ConvertToGlobalUav;
        }
        return TransitionBarrierAction::Skip;
    }
    return TransitionBarrierAction::Forward;
}

bool CanTransitionCommonCopyResource(
    ID3D12Resource* resource, CommandListCoreSideState* side = nullptr) noexcept
{
    return QueryHeapTransitionClassCached(resource, side) == 1u;
}

UINT ComputeMaxTextureSubresources(const D3D12_RESOURCE_DESC& desc) noexcept
{
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return 1u;
    }
    const UINT mips = desc.MipLevels > 0u ? static_cast<UINT>(desc.MipLevels) : 1u;
    const UINT slices = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? 1u
        : (desc.DepthOrArraySize > 0u ? static_cast<UINT>(desc.DepthOrArraySize) : 1u);
    return mips * slices * 2u;
}

struct CommonCopyBarrierContext {
    D3D12_RESOURCE_BARRIER pre[2]{};
    D3D12_RESOURCE_BARRIER post[2]{};
    UINT count = 0u;
    bool emitted = false;

    void AddTransition(
        ID3D12Resource* res, UINT subresource, D3D12_RESOURCE_STATES copyState,
        CommandListCoreSideState* side = nullptr,
        D3D12_RESOURCE_STATES previous = D3D12_RESOURCE_STATE_COMMON) noexcept
    {
        if (!res || previous == copyState || count >= 2u || !CanTransitionCommonCopyResource(res, side)) {
            return;
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        b.Transition.pResource = res;
        b.Transition.Subresource = subresource;
        b.Transition.StateBefore = previous;
        b.Transition.StateAfter = copyState;
        pre[count] = b;
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        post[count] = b;
        ++count;
    }

    static HRESULT PreSync(
        ID3D12GraphicsCommandList* list, ID3D12Resource*, bool, void* ctx) noexcept
    {
        auto* self = static_cast<CommonCopyBarrierContext*>(ctx);
        if (self && list && self->count > 0u && !self->emitted) {
            list->ResourceBarrier(self->count, self->pre);
            self->emitted = true;
        }
        return S_OK;
    }

    void Restore(ID3D12GraphicsCommandList* list) noexcept
    {
        if (list && emitted && count > 0u) {
            list->ResourceBarrier(count, post);
            emitted = false;
        }
    }
};

bool IsUmaCopyProcessShuttingDown() noexcept
{
    using RtlDllShutdownInProgressFn = BOOLEAN(NTAPI*)();
    static const auto s_fn = reinterpret_cast<RtlDllShutdownInProgressFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlDllShutdownInProgress"));
    return s_fn && s_fn() != FALSE;
}

ULONG ProbeUmaCopyComRefCount(ID3D12Resource* resource) noexcept
{
    if (!resource) {
        return 0u;
    }
    resource->AddRef();
    return resource->Release();
}

bool IsUmaCopyRangeAccessible(UINT64 base, UINT64 len, bool needWrite) noexcept
{
    if (base == 0ull || len == 0ull || base > UINTPTR_MAX || len > UINTPTR_MAX - base) {
        return false;
    }
    UINT64 cur = base;
    UINT64 rem = len;
    while (rem > 0ull) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(cur)), &mbi, sizeof(mbi))) {
            return false;
        }
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
            return false;
        }
        if (needWrite) {
            const DWORD p = mbi.Protect & 0xFFu;
            if (p != PAGE_READWRITE && p != PAGE_WRITECOPY &&
                p != PAGE_EXECUTE_READWRITE && p != PAGE_EXECUTE_WRITECOPY) {
                return false;
            }
        }
        const UINT64 segBase = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(mbi.BaseAddress));
        const UINT64 segEnd = segBase + static_cast<UINT64>(mbi.RegionSize);
        if (segEnd <= cur) {
            return false;
        }
        const UINT64 avail = segEnd - cur;
        const UINT64 step = (rem < avail) ? rem : avail;
        cur += step;
        rem -= step;
    }
    return true;
}

bool IsScarlettUmaRangeAccessible(UINT64 rawBase, UINT64 offset, UINT64 len, bool needWrite) noexcept
{
    if (rawBase == 0ull || len == 0ull ||
        offset > UINTPTR_MAX - rawBase || len > UINTPTR_MAX - (rawBase + offset)) {
        return false;
    }
    const UINT64 rawStart = rawBase + offset;
    const UINT64 rawEndLast = rawStart + (len - 1ull);
    if ((rawStart >> 16) == (rawEndLast >> 16)) {
        const UINT64 tAddr = pc_compat::TranslateScarlettUmaAlias(rawStart);
        return tAddr != 0ull && len <= UINTPTR_MAX - tAddr &&
               IsUmaCopyRangeAccessible(tAddr, len, needWrite);
    }
    UINT64 curRaw = rawStart;
    UINT64 rem = len;
    while (rem > 0ull) {
        const UINT64 pageRem = 0x10000ull - (curRaw & 0xFFFFull);
        const UINT64 chunk = (rem < pageRem) ? rem : pageRem;
        const UINT64 tChunk = pc_compat::TranslateScarlettUmaAlias(curRaw);
        if (tChunk == 0ull || chunk > UINTPTR_MAX - tChunk ||
            !IsUmaCopyRangeAccessible(tChunk, chunk, needWrite)) {
            return false;
        }
        curRaw += chunk;
        rem -= chunk;
    }
    return true;
}


bool TryRecordPlacedBufferReadback(
    ScarlettCommandList* list, CommandListCoreSideState* side,
    const D3D12_TEXTURE_COPY_LOCATION& destination,
    UINT dstX, UINT dstY, UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION& source, const D3D12_BOX* sourceBox,
    HRESULT& hr) noexcept
{
    if (!side || destination.Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT ||
        destination.PlacedFootprint.Footprint.Format == DXGI_FORMAT_UNKNOWN ||
        source.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
        !TranslatedOnlyModeEnabled() || !ScarlettGraphicsMockEnabled()) {
        return false;
    }
    auto* const titleBuffer = pc_compat::ScarlettResource::TryFromResource(destination.pResource);
    if (!titleBuffer || !titleBuffer->ActiveCpuAddress()) {
        return false;
    }
    if (!titleBuffer->IsDefaultHeap()) {
        D3D12_HEAP_PROPERTIES prelimDstHeap{};
        if (FAILED(titleBuffer->GetHeapProperties(&prelimDstHeap, nullptr)) ||
            prelimDstHeap.Type != D3D12_HEAP_TYPE_READBACK) {
            return false;
        }
    }
    auto* const dstNative = pc_compat::ScarlettResource::Unwrap(destination.pResource);
    auto* const srcNative = pc_compat::ScarlettResource::Unwrap(source.pResource);
    if (!srcNative || !dstNative || srcNative == dstNative || !list->cachedDesktopDevice) {
        hr = E_INVALIDARG;
        return true;
    }
    ComPtr<ID3D12Device> srcDevice;
    ComPtr<ID3D12Device> dstDevice;
    if (FAILED(srcNative->GetDevice(IID_PPV_ARGS(srcDevice.GetAddressOf()))) ||
        FAILED(dstNative->GetDevice(IID_PPV_ARGS(dstDevice.GetAddressOf()))) ||
        srcDevice.Get() != list->cachedDesktopDevice.Get() || srcDevice.Get() != dstDevice.Get()) {
        hr = E_INVALIDARG;
        return true;
    }

    D3D12_HEAP_PROPERTIES dstHeap{};
    D3D12_HEAP_PROPERTIES srcHeap{};
    if (FAILED(dstNative->GetHeapProperties(&dstHeap, nullptr)) ||
        FAILED(srcNative->GetHeapProperties(&srcHeap, nullptr)) ||
        dstHeap.Type == D3D12_HEAP_TYPE_UPLOAD ||
        dstHeap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD ||
        (!titleBuffer->IsDefaultHeap() && dstHeap.Type != D3D12_HEAP_TYPE_READBACK) ||
        srcHeap.Type == D3D12_HEAP_TYPE_READBACK) {
        return false;
    }
    // Guard against over-allocating readback staging for large >= 1 MiB DEFAULT/WC buffers.
    if (dstHeap.Type != D3D12_HEAP_TYPE_READBACK) {
        constexpr UINT64 kMaxDefaultPlacedTexReadbackBytes = 512ull * 1024ull;
        const auto& fp = destination.PlacedFootprint.Footprint;
        const UINT64 estHeight = sourceBox && sourceBox->bottom > sourceBox->top
            ? static_cast<UINT64>(sourceBox->bottom - sourceBox->top)
            : static_cast<UINT64>(fp.Height);
        if (estHeight > 0ull && fp.RowPitch > 0u &&
            (estHeight > kMaxDefaultPlacedTexReadbackBytes / static_cast<UINT64>(fp.RowPitch))) {
            pc_compat::NotePlacedBufferReadbackRejectedTooLarge();
            return false;
        }
    }

    pc_compat::PlacedBufferReadback readback;
    hr = pc_compat::PreparePlacedBufferReadback(
        *srcDevice.Get(), *titleBuffer, *dstNative, *srcNative, destination.PlacedFootprint,
        dstX, dstY, dstZ, source.SubresourceIndex, sourceBox, readback);
    if (hr == S_FALSE) {
        return false;
    }
    if (FAILED(hr)) {
        return true;
    }
    if (!IsScarlettUmaRangeAccessible(reinterpret_cast<UINT_PTR>(readback.titleBacking),
                                     readback.destinationOffset, readback.DestinationSpan(), true)) {
        return false;
    }
    readback.CaptureMappingGeneration();
    try {
        side->placedBufferReadbacks.push_back(std::move(readback));
    } catch (const std::bad_alloc&) {
        hr = E_OUTOFMEMORY;
        return true;
    }
    pc_compat::NotePlacedBufferReadbackQueued();

    const auto& recorded = side->placedBufferReadbacks.back();
    CommonCopyBarrierContext barriers{};
    if (dstHeap.Type != D3D12_HEAP_TYPE_READBACK) {
        barriers.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_COPY_DEST, side);
    }
    if (HasClearRestoreCommonTag(srcNative, side)) {
        barriers.AddTransition(srcNative, source.SubresourceIndex, D3D12_RESOURCE_STATE_COPY_SOURCE, side);
    }
    CommonCopyBarrierContext::PreSync(list->desktop.Get(), srcNative, true, &barriers);
    auto nativeDestination = destination;
    nativeDestination.pResource = dstNative;
    pc_compat::RecordPlacedBufferReadback(
        *list->desktop.Get(), recorded, nativeDestination, dstX, dstY, source.SubresourceIndex);
    barriers.Restore(list->desktop.Get());
    pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
        dstNative, recorded.destinationOffset, recorded.DestinationSpan());
    g_umaCopySyncTelemetry.texSubSrc.fetch_add(1ull, std::memory_order_relaxed);
    return true;
}

bool CopyFromScarlettUmaCpu(void* dstHost, UINT64 rawSrcBase, UINT64 srcOffset, UINT64 bytes) noexcept
{
    if (!dstHost || rawSrcBase == 0ull || bytes == 0ull ||
        srcOffset > UINTPTR_MAX - rawSrcBase || bytes > UINTPTR_MAX - (rawSrcBase + srcOffset)) {
        return false;
    }
    const UINT64 rawStart = rawSrcBase + srcOffset;
    const UINT64 rawEndLast = rawStart + (bytes - 1ull);
    if ((rawStart >> 16) == (rawEndLast >> 16)) {
        const UINT64 tAddr = pc_compat::TranslateScarlettUmaAlias(rawStart);
        if (tAddr == 0ull || bytes > UINTPTR_MAX - tAddr) {
            return false;
        }
        return FastSehCopyCurrentProcessMemory(
            dstHost,
            reinterpret_cast<const void*>(static_cast<UINT_PTR>(tAddr)),
            static_cast<SIZE_T>(bytes));
    }
    auto* outBytes = static_cast<std::byte*>(dstHost);
    UINT64 curRaw = rawStart;
    UINT64 rem = bytes;
    while (rem > 0ull) {
        const UINT64 pageRem = 0x10000ull - (curRaw & 0xFFFFull);
        const UINT64 chunk = (rem < pageRem) ? rem : pageRem;
        const UINT64 tChunk = pc_compat::TranslateScarlettUmaAlias(curRaw);
        if (tChunk == 0ull || chunk > UINTPTR_MAX - tChunk ||
            !FastSehCopyCurrentProcessMemory(
                outBytes,
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(tChunk)),
                static_cast<SIZE_T>(chunk))) {
            return false;
        }
        outBytes += chunk;
        curRaw += chunk;
        rem -= chunk;
    }
    return true;
}

bool WriteToScarlettUmaCpu(UINT64 rawDstBase, UINT64 dstOffset, const void* srcHost, UINT64 bytes) noexcept
{
    if (!srcHost || rawDstBase == 0ull || bytes == 0ull ||
        dstOffset > UINTPTR_MAX - rawDstBase || bytes > UINTPTR_MAX - (rawDstBase + dstOffset)) {
        return false;
    }
    const UINT64 rawStart = rawDstBase + dstOffset;
    const UINT64 rawEndLast = rawStart + (bytes - 1ull);
    if ((rawStart >> 16) == (rawEndLast >> 16)) {
        const UINT64 tAddr = pc_compat::TranslateScarlettUmaAlias(rawStart);
        if (tAddr == 0ull || bytes > UINTPTR_MAX - tAddr) {
            return false;
        }
        return FastSehCopyCurrentProcessMemory(
            reinterpret_cast<void*>(static_cast<UINT_PTR>(tAddr)),
            srcHost,
            static_cast<SIZE_T>(bytes));
    }
    const auto* inBytes = static_cast<const std::byte*>(srcHost);
    UINT64 curRaw = rawStart;
    UINT64 rem = bytes;
    while (rem > 0ull) {
        const UINT64 pageRem = 0x10000ull - (curRaw & 0xFFFFull);
        const UINT64 chunk = (rem < pageRem) ? rem : pageRem;
        const UINT64 tChunk = pc_compat::TranslateScarlettUmaAlias(curRaw);
        if (tChunk == 0ull || chunk > UINTPTR_MAX - tChunk ||
            !FastSehCopyCurrentProcessMemory(
                reinterpret_cast<void*>(static_cast<UINT_PTR>(tChunk)),
                inBytes,
                static_cast<SIZE_T>(chunk))) {
            return false;
        }
        inBytes += chunk;
        curRaw += chunk;
        rem -= chunk;
    }
    return true;
}

class SmallReadbackStagingPool final {
public:
    static constexpr size_t kMaxPooledBuffers = 16u;
    static constexpr UINT64 kMaxPooledTotalBytes = 4ull * 1024ull * 1024ull;
    static constexpr UINT64 kBucketAlignBytes = 4096ull;

    static SmallReadbackStagingPool& Instance() noexcept
    {
        static SmallReadbackStagingPool s_pool;
        return s_pool;
    }

    ~SmallReadbackStagingPool() noexcept
    {
        using RtlDllShutdownInProgressFn = BOOLEAN(WINAPI*)();
        HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        auto fn = ntdll
            ? reinterpret_cast<RtlDllShutdownInProgressFn>(::GetProcAddress(ntdll, "RtlDllShutdownInProgress"))
            : nullptr;
        if (fn && fn() != 0) {
            for (auto& e : entries_) {
                static_cast<void>(e.buffer.Detach());
            }
            entries_.clear();
            return;
        }
        entries_.clear();
    }

    bool Acquire(ID3D12Device* device, UINT64 minBytes, ComPtr<ID3D12Resource>& outBuf) noexcept
    {
        outBuf.Reset();
        if (!device || minBytes == 0ull) {
            return false;
        }
        const UINT64 allocBytes = (minBytes + (kBucketAlignBytes - 1ull)) & ~(kBucketAlignBytes - 1ull);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            size_t bestIdx = entries_.size();
            UINT64 bestCap = UINT64_MAX;
            for (size_t i = 0u; i < entries_.size(); ++i) {
                auto& e = entries_[i];
                if (!e.buffer || e.deviceKey != device) {
                    continue;
                }
                if (e.capacityBytes < minBytes || e.capacityBytes > allocBytes * 2ull) {
                    continue;
                }
                e.buffer->AddRef();
                const ULONG refs = e.buffer->Release();
                if (refs == 1u && e.capacityBytes < bestCap) {
                    bestCap = e.capacityBytes;
                    bestIdx = i;
                }
            }
            if (bestIdx < entries_.size()) {
                outBuf = entries_[bestIdx].buffer;
                return true;
            }
        }

        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = allocBytes;
        rbDesc.Height = 1u;
        rbDesc.DepthOrArraySize = 1u;
        rbDesc.MipLevels = 1u;
        rbDesc.SampleDesc.Count = 1u;
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES rbHeap{};
        rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
        rbHeap.CreationNodeMask = 1u;
        rbHeap.VisibleNodeMask = 1u;
        ComPtr<ID3D12Resource> created;
        if (FAILED(device->CreateCommittedResource(
                &rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, IID_PPV_ARGS(created.GetAddressOf()))) || !created) {
            return false;
        }
        outBuf = created;

        std::lock_guard<std::mutex> lock(mutex_);
        if (entries_.size() < kMaxPooledBuffers && totalBytes_ + allocBytes <= kMaxPooledTotalBytes) {
            try {
                entries_.push_back(Entry{device, std::move(created), allocBytes});
                totalBytes_ += allocBytes;
            } catch (...) {
            }
        }
        return true;
    }

private:
    struct Entry {
        ID3D12Device* deviceKey = nullptr;
        ComPtr<ID3D12Resource> buffer;
        UINT64 capacityBytes = 0ull;
    };
    std::mutex mutex_;
    std::vector<Entry> entries_;
    UINT64 totalBytes_ = 0ull;
};

bool TryQueueBufferCpuReadback(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    ID3D12Resource* rawDest,
    ID3D12Resource* dstNative,
    UINT64 dstOffset,
    UINT64 copyBytes,
    bool forceSmallDefault = false) noexcept
{
    if (!self || self->closed || !self->desktop || !rawDest || !dstNative || copyBytes == 0ull) {
        return false;
    }
    if (!TranslatedOnlyModeEnabled() || !ScarlettGraphicsMockEnabled()) {
        return false;
    }
    constexpr UINT64 kMaxSmallDefaultReadbackBytes = 256ull * 1024ull;
    constexpr UINT64 kMaxForcedDefaultReadbackBytes = 512ull * 1024ull;
    constexpr UINT64 kMaxReadbackHeapPublishBytes = 64ull * 1024ull * 1024ull;
    auto* const dstProxy = pc_compat::ScarlettResource::TryFromResource(rawDest);
    if (!dstProxy || !dstProxy->ActiveCpuAddress()) {
        return false;
    }
    D3D12_HEAP_PROPERTIES dstHeap{};
    if (FAILED(dstNative->GetHeapProperties(&dstHeap, nullptr))) {
        return false;
    }
    const bool isReadbackHeap = (dstHeap.Type == D3D12_HEAP_TYPE_READBACK);
    const bool isSmallDefault =
        (dstHeap.Type == D3D12_HEAP_TYPE_DEFAULT || dstHeap.Type == D3D12_HEAP_TYPE_CUSTOM) &&
        (copyBytes <= kMaxSmallDefaultReadbackBytes ||
         (forceSmallDefault && copyBytes <= kMaxForcedDefaultReadbackBytes));
    if (!isReadbackHeap && !isSmallDefault) {
        if (copyBytes >= (1024ull * 1024ull)) {
            pc_compat::NotePlacedBufferReadbackRejectedTooLarge();
        }
        return false;
    }
    if (copyBytes > kMaxReadbackHeapPublishBytes ||
        copyBytes > static_cast<UINT64>((std::numeric_limits<UINT>::max)())) {
        return false;
    }
    const UINT64 cpuBytes = dstProxy->ActiveCpuBytes();
    if (dstOffset > cpuBytes || copyBytes > cpuBytes - dstOffset) {
        return false;
    }
    const UINT64 rawDstAddr = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(dstProxy->ActiveCpuAddress()));
    if (!IsScarlettUmaRangeAccessible(rawDstAddr, dstOffset, copyBytes, /*needWrite=*/true)) {
        return false;
    }
    CommandListCoreSideState* const activeSide = side ? side : GetOrCreateSideState(self);
    if (!activeSide) {
        return false;
    }

    pc_compat::PlacedBufferReadback rb{};
    rb.source = dstNative;
    rb.destination = dstNative;
    rb.titleBuffer = dstProxy;
    rb.titleBacking = dstProxy->ActiveCpuAddress();
    rb.destinationOffset = dstOffset;
    rb.titlePitch = static_cast<UINT>(copyBytes);
    rb.rowBytes = static_cast<UINT>(copyBytes);
    rb.hostFootprint.Footprint.Format = DXGI_FORMAT_UNKNOWN;
    rb.hostFootprint.Footprint.Width = static_cast<UINT>(copyBytes);
    rb.hostFootprint.Footprint.Height = 1u;
    rb.hostFootprint.Footprint.Depth = 1u;
    rb.hostFootprint.Footprint.RowPitch = static_cast<UINT>(copyBytes);

    if (isReadbackHeap) {
        rb.readback = dstNative;
        rb.hostFootprint.Offset = dstOffset;
    } else {
        ID3D12Device* device = self->cachedDesktopDevice.Get();
        ComPtr<ID3D12Device> fetchedDev;
        if (!device && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fetchedDev.GetAddressOf())))) {
            device = fetchedDev.Get();
        }
        if (!device) {
            return false;
        }
        ComPtr<ID3D12Resource> stagingRb;
        if (!SmallReadbackStagingPool::Instance().Acquire(device, copyBytes, stagingRb) || !stagingRb) {
            return false;
        }
        CommonCopyBarrierContext barrierCtx{};
        barrierCtx.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_COPY_SOURCE, activeSide,
                                 self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
        CommonCopyBarrierContext::PreSync(self->desktop.Get(), dstNative, true, &barrierCtx);
        self->desktop->CopyBufferRegion(stagingRb.Get(), 0ull, dstNative, dstOffset, copyBytes);
        barrierCtx.Restore(self->desktop.Get());
        rb.readback = std::move(stagingRb);
        rb.hostFootprint.Offset = 0ull;
    }

    rb.CaptureMappingGeneration();
    try {
        activeSide->placedBufferReadbacks.push_back(std::move(rb));
    } catch (const std::bad_alloc&) {
        return false;
    }
    pc_compat::NotePlacedBufferReadbackQueued();
    return true;
}

bool MirrorScarlettUmaCpuToCpu(
    UINT64 rawDstBase, UINT64 dstOffset, UINT64 rawSrcBase, UINT64 srcOffset, UINT64 bytes) noexcept
{
    if (rawDstBase == 0ull || rawSrcBase == 0ull || bytes == 0ull ||
        dstOffset > UINTPTR_MAX - rawDstBase || bytes > UINTPTR_MAX - (rawDstBase + dstOffset) ||
        srcOffset > UINTPTR_MAX - rawSrcBase || bytes > UINTPTR_MAX - (rawSrcBase + srcOffset)) {
        return false;
    }
    const UINT64 rawDstStart = rawDstBase + dstOffset;
    const UINT64 rawSrcStart = rawSrcBase + srcOffset;
    const UINT64 rawDstEndLast = rawDstStart + (bytes - 1ull);
    const UINT64 rawSrcEndLast = rawSrcStart + (bytes - 1ull);
    if ((rawDstStart >> 16) == (rawDstEndLast >> 16) &&
        (rawSrcStart >> 16) == (rawSrcEndLast >> 16)) {
        const UINT64 tDst = pc_compat::TranslateScarlettUmaAlias(rawDstStart);
        const UINT64 tSrc = pc_compat::TranslateScarlettUmaAlias(rawSrcStart);
        if (tDst == 0ull || tSrc == 0ull ||
            bytes > UINTPTR_MAX - tDst || bytes > UINTPTR_MAX - tSrc ||
            !IsUmaCopyRangeAccessible(tSrc, bytes, /*needWrite=*/false) ||
            !IsUmaCopyRangeAccessible(tDst, bytes, /*needWrite=*/true)) {
            return false;
        }
        return SehMemmove(
            reinterpret_cast<void*>(static_cast<UINT_PTR>(tDst)),
            reinterpret_cast<const void*>(static_cast<UINT_PTR>(tSrc)),
            static_cast<size_t>(bytes));
    }
    UINT64 curDst = rawDstStart;
    UINT64 curSrc = rawSrcStart;
    UINT64 rem = bytes;
    while (rem > 0ull) {
        const UINT64 dstPageRem = 0x10000ull - (curDst & 0xFFFFull);
        const UINT64 srcPageRem = 0x10000ull - (curSrc & 0xFFFFull);
        UINT64 chunk = (dstPageRem < srcPageRem) ? dstPageRem : srcPageRem;
        if (rem < chunk) {
            chunk = rem;
        }
        const UINT64 tDst = pc_compat::TranslateScarlettUmaAlias(curDst);
        const UINT64 tSrc = pc_compat::TranslateScarlettUmaAlias(curSrc);
        if (tDst == 0ull || tSrc == 0ull ||
            chunk > UINTPTR_MAX - tDst || chunk > UINTPTR_MAX - tSrc ||
            !IsUmaCopyRangeAccessible(tSrc, chunk, /*needWrite=*/false) ||
            !IsUmaCopyRangeAccessible(tDst, chunk, /*needWrite=*/true) ||
            !SehMemmove(
                reinterpret_cast<void*>(static_cast<UINT_PTR>(tDst)),
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(tSrc)),
                static_cast<size_t>(chunk))) {
            return false;
        }
        curDst += chunk;
        curSrc += chunk;
        rem -= chunk;
    }
    return true;
}

struct UmaCopyStagingSlab {
    ID3D12Device* deviceKey = nullptr;
    ComPtr<ID3D12Resource> buffer;
    std::byte* mapped = nullptr;
    UINT64 capacity = 0ull;
    UINT64 cursor = 0ull;
    UINT64 lastUsedSeq = 0ull;
    bool isGpuUploadHeap = false;
    std::weak_ptr<pc_compat::ScarlettVramBudget> budgetWeak;
    bool accountedInBudget = false;

    ~UmaCopyStagingSlab() noexcept
    {
        if (IsUmaCopyProcessShuttingDown()) {
            mapped = nullptr;
            static_cast<void>(buffer.Detach());
            return;
        }
        if (buffer && mapped) {
            const D3D12_RANGE emptyRange{0, 0};
            buffer->Unmap(0u, &emptyRange);
        }
        mapped = nullptr;
        buffer.Reset();
        if (accountedInBudget && capacity > 0ull) {
            if (auto budget = budgetWeak.lock()) {
                if (isGpuUploadHeap) {
                    budget->RecordPooledGpuUploadFree(capacity);
                } else {
                    budget->RecordStagingFree(capacity);
                }
            }
            accountedInBudget = false;
        }
    }
};

class UmaCopyStagingPool final {
public:
    static constexpr UINT64 kSlabBytes = 8ull * 1024ull * 1024ull;
    static constexpr UINT64 kFallbackBarCopyBytes = 64ull * 1024ull;
    static constexpr UINT64 kMaxOneShotBarCopyBytes = 64ull * 1024ull * 1024ull;
    static constexpr size_t kFallbackMaxBarSlabs = 2u;
    static constexpr size_t kMaxIdleSlabsToKeep = 2u;

    static UmaCopyStagingPool& Instance() noexcept
    {
        static UmaCopyStagingPool s_pool;
        return s_pool;
    }

    bool AcquireSlice(
        ID3D12Device* device,
        UINT64 sizeBytes,
        UINT64 alignment,
        bool allowBar,
        ComPtr<ID3D12Resource>& outResource,
        std::byte*& outMapped,
        UINT64& outOffset,
        bool& outNeedsUnmap) noexcept
    {
        outResource.Reset();
        outMapped = nullptr;
        outOffset = 0ull;
        outNeedsUnmap = false;
        if (!device || sizeBytes == 0ull) {
            return false;
        }
        const auto headroom = pc_compat::QueryDynamicGpuUploadHeadroom(device, nullptr, kSlabBytes);
        const UINT64 effectiveAlign = (alignment > 16ull) ? alignment : 16ull;
        if (sizeBytes > kSlabBytes) {
            const bool tryOneShotBar =
                allowBar &&
                headroom.hardwareSupported &&
                headroom.hasBudget &&
                !headroom.localVramUnderPressure &&
                sizeBytes <= kMaxOneShotBarCopyBytes &&
                sizeBytes <= headroom.maxSingleDirectUploadBytes &&
                sizeBytes <= headroom.availableLocalUploadHeadroomBytes;
            bool usedOneShotBar = false;
            if (!CreateOneShotStaging(device, sizeBytes, tryOneShotBar,
                                      outResource, outMapped, outNeedsUnmap, usedOneShotBar)) {
                return false;
            }
            auto& stagedBytes = usedOneShotBar ? g_umaCopySyncTelemetry.barCopyBytes
                                               : g_umaCopySyncTelemetry.systemCopyBytes;
            stagedBytes.fetch_add(sizeBytes, std::memory_order_relaxed);
            return true;
        }

        const UINT64 dynamicMaxBarCopyBytes =
            headroom.hasBudget ? headroom.maxBarCopyBytes : kFallbackBarCopyBytes;
        const size_t dynamicMaxBarSlabs =
            headroom.hasBudget
                ? static_cast<size_t>(headroom.maxBarStagingBudgetBytes / kSlabBytes)
                : kFallbackMaxBarSlabs;
        const bool preferBar =
            allowBar &&
            headroom.hardwareSupported &&
            !headroom.localVramUnderPressure &&
            dynamicMaxBarSlabs > 0u &&
            sizeBytes <= dynamicMaxBarCopyBytes;
        std::lock_guard<std::mutex> lock(mutex_);
        ++useSeq_;

        UmaCopyStagingSlab* chosen = nullptr;
        UINT64 chosenOffset = 0ull;
        UmaCopyStagingSlab* systemFallback = nullptr;
        UINT64 systemOffset = 0ull;
        size_t barCount = 0u;
        size_t idleCount = 0u;

        for (auto& slab : slabs_) {
            if (!slab || !slab->buffer || !slab->mapped) {
                continue;
            }
            const bool idle = (ProbeUmaCopyComRefCount(slab->buffer.Get()) == 1u);
            if (idle) {
                slab->cursor = 0ull;
                ++idleCount;
            }
            if (slab->deviceKey != device) {
                continue;
            }
            barCount += slab->isGpuUploadHeap ? 1u : 0u;
            const UINT64 alignedOff = (slab->cursor + (effectiveAlign - 1ull)) & ~(effectiveAlign - 1ull);
            if (alignedOff <= slab->capacity && sizeBytes <= slab->capacity - alignedOff) {
                if (slab->isGpuUploadHeap != preferBar) {
                    if (!slab->isGpuUploadHeap) {
                        systemFallback = slab.get();
                        systemOffset = alignedOff;
                    }
                    continue;
                }
                if (!chosen || (slab->cursor > 0ull && chosen->cursor == 0ull) ||
                    (slab->lastUsedSeq > chosen->lastUsedSeq && slab->cursor > 0ull)) {
                    chosen = slab.get();
                    chosenOffset = alignedOff;
                }
            }
        }

        bool canCreateBar = false;
        if (!chosen && preferBar && barCount < dynamicMaxBarSlabs) {
            if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
                canCreateBar = budget->HasLocalUploadRoom(kSlabBytes);
            } else if (!headroom.hasBudget) {
                canCreateBar = true;
            }
        }
        if (!chosen && !canCreateBar && systemFallback) {
            chosen = systemFallback;
            chosenOffset = systemOffset;
        }
        if (!chosen) {
            auto created = CreateSlab(device, canCreateBar);
            if (!created) {
                return false;
            }
            if (created->isGpuUploadHeap) {
                ++barCount;
            }
            try {
                slabs_.push_back(std::move(created));
            } catch (...) {
                return false;
            }
            chosen = slabs_.back().get();
            chosenOffset = 0ull;
        }

        outResource = chosen->buffer;
        outMapped = chosen->mapped + chosenOffset;
        outOffset = chosenOffset;
        chosen->cursor = chosenOffset + sizeBytes;
        chosen->lastUsedSeq = useSeq_;
        auto& stagedBytes = chosen->isGpuUploadHeap ? g_umaCopySyncTelemetry.barCopyBytes
                                                   : g_umaCopySyncTelemetry.systemCopyBytes;
        stagedBytes.fetch_add(sizeBytes, std::memory_order_relaxed);

        if (barCount > dynamicMaxBarSlabs) {
            for (auto it = slabs_.begin(); it != slabs_.end() && barCount > dynamicMaxBarSlabs;) {
                const auto& s = *it;
                if (s && s.get() != chosen && s->isGpuUploadHeap && s->buffer &&
                    s->cursor == 0ull && ProbeUmaCopyComRefCount(s->buffer.Get()) == 1u) {
                    it = slabs_.erase(it);
                    --barCount;
                    if (idleCount > 0u) {
                        --idleCount;
                    }
                } else {
                    ++it;
                }
            }
        }

        if (idleCount > kMaxIdleSlabsToKeep) {
            size_t dropped = 0u;
            const size_t toDrop = idleCount - kMaxIdleSlabsToKeep;
            for (auto it = slabs_.begin(); it != slabs_.end() && dropped < toDrop;) {
                const auto& s = *it;
                if (s && s.get() != chosen && s->buffer &&
                    s->cursor == 0ull && ProbeUmaCopyComRefCount(s->buffer.Get()) == 1u) {
                    it = slabs_.erase(it);
                    ++dropped;
                } else {
                    ++it;
                }
            }
        }
        return true;
    }

private:
    static HRESULT CreateUploadBuffer(
        ID3D12Device* device,
        UINT64 widthBytes,
        bool tryGpuUpload,
        ComPtr<ID3D12Resource>& outBuf,
        bool& outUsedGpuUpload) noexcept
    {
        outBuf.Reset();
        outUsedGpuUpload = false;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = widthBytes;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1u, 0u};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;

        if (tryGpuUpload) {
            D3D12_HEAP_PROPERTIES gpuHeap{};
            gpuHeap.Type = D3D12_HEAP_TYPE_GPU_UPLOAD;
            gpuHeap.CreationNodeMask = 1u;
            gpuHeap.VisibleNodeMask = 1u;
            if (SUCCEEDED(device->CreateCommittedResource(
                    &gpuHeap, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_COMMON, nullptr,
                    IID_PPV_ARGS(outBuf.GetAddressOf()))) && outBuf) {
                outUsedGpuUpload = true;
                return S_OK;
            }
            outBuf.Reset();
        }

        D3D12_HEAP_PROPERTIES uploadHeap{};
        uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        uploadHeap.CreationNodeMask = 1u;
        uploadHeap.VisibleNodeMask = 1u;
        return device->CreateCommittedResource(
            &uploadHeap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(outBuf.GetAddressOf()));
    }

    static std::unique_ptr<UmaCopyStagingSlab> CreateSlab(
        ID3D12Device* device, bool tryGpuUpload) noexcept
    {
        ComPtr<ID3D12Resource> buffer;
        bool usedGpuUpload = false;
        if (FAILED(CreateUploadBuffer(device, kSlabBytes, tryGpuUpload,
                                      buffer, usedGpuUpload)) || !buffer) {
            return nullptr;
        }
        void* mappedPtr = nullptr;
        const D3D12_RANGE emptyRange{0, 0};
        if (FAILED(buffer->Map(0u, &emptyRange, &mappedPtr)) || !mappedPtr) {
            return nullptr;
        }
        auto slab = std::unique_ptr<UmaCopyStagingSlab>(new (std::nothrow) UmaCopyStagingSlab());
        if (!slab) {
            buffer->Unmap(0u, &emptyRange);
            return nullptr;
        }
        slab->deviceKey = device;
        slab->buffer = std::move(buffer);
        slab->mapped = static_cast<std::byte*>(mappedPtr);
        slab->capacity = kSlabBytes;
        slab->cursor = 0ull;
        slab->isGpuUploadHeap = usedGpuUpload;
        if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
            if (usedGpuUpload) {
                budget->RecordPooledGpuUploadAlloc(kSlabBytes);
            } else {
                budget->RecordStagingAlloc(kSlabBytes);
            }
            slab->budgetWeak = budget;
            slab->accountedInBudget = true;
        }
        if (usedGpuUpload) {
            g_umaCopySyncTelemetry.gpuUploadSlabs.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            g_umaCopySyncTelemetry.stdUploadSlabs.fetch_add(1ull, std::memory_order_relaxed);
        }
        return slab;
    }

    static bool CreateOneShotStaging(
        ID3D12Device* device,
        UINT64 sizeBytes,
        bool tryGpuUpload,
        ComPtr<ID3D12Resource>& outResource,
        std::byte*& outMapped,
        bool& outNeedsUnmap,
        bool& outUsedGpuUpload) noexcept
    {
        outUsedGpuUpload = false;
        if (sizeBytes > UINT64_MAX - 4095ull) {
            return false;
        }
        const UINT64 allocWidth = (sizeBytes + 4095ull) & ~4095ull;
        ComPtr<ID3D12Resource> buffer;
        bool usedGpuUpload = false;
        if (FAILED(CreateUploadBuffer(device, allocWidth, tryGpuUpload,
                                      buffer, usedGpuUpload)) || !buffer) {
            return false;
        }
        void* mappedPtr = nullptr;
        const D3D12_RANGE emptyRange{0, 0};
        if (FAILED(buffer->Map(0u, &emptyRange, &mappedPtr)) || !mappedPtr) {
            return false;
        }
        outResource = std::move(buffer);
        outMapped = static_cast<std::byte*>(mappedPtr);
        outNeedsUnmap = true;
        outUsedGpuUpload = usedGpuUpload;
        return true;
    }

    std::mutex mutex_;
    std::vector<std::unique_ptr<UmaCopyStagingSlab>> slabs_;
    UINT64 useSeq_ = 0ull;
};

bool ComputePlacedFootprintCopySpan(
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& placed,
    UINT64 srcBufferWidth,
    UINT64& outCopyBytes,
    UINT64& outAllocBytes) noexcept
{
    outCopyBytes = 0ull;
    outAllocBytes = 0ull;
    const auto& fp = placed.Footprint;
    if (placed.Offset >= srcBufferWidth || fp.Width == 0u || fp.Height == 0u || fp.RowPitch == 0u) {
        return false;
    }
    const UINT64 depth = fp.Depth > 0u ? static_cast<UINT64>(fp.Depth) : 1ull;
    UINT64 blockDim = 1ull;
    UINT64 elemOrBlockBytes = 0ull;
    switch (fp.Format) {
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
        blockDim = 4ull;
        elemOrBlockBytes = 8ull;
        break;
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        blockDim = 4ull;
        elemOrBlockBytes = 16ull;
        break;
    default:
        blockDim = 1ull;
        elemOrBlockBytes = pc_compat::GpuWrittenResourceTracker::EstimateFormatElementBytes(fp.Format);
        break;
    }
    const UINT64 numRows = (static_cast<UINT64>(fp.Height) + (blockDim - 1ull)) / blockDim;
    if (numRows == 0ull || depth > UINT64_MAX / numRows) {
        return false;
    }
    const UINT64 totalRows = numRows * depth;
    const UINT64 rowPitch = static_cast<UINT64>(fp.RowPitch);
    if (totalRows > UINT64_MAX / rowPitch) {
        return false;
    }
    const UINT64 fullPitchedBytes = totalRows * rowPitch;
    UINT64 lastRowBytes = rowPitch;
    if (elemOrBlockBytes > 0ull) {
        const UINT64 blocksX = (static_cast<UINT64>(fp.Width) + (blockDim - 1ull)) / blockDim;
        if (blocksX <= UINT64_MAX / elemOrBlockBytes) {
            const UINT64 tightLastRow = blocksX * elemOrBlockBytes;
            if (tightLastRow > 0ull && tightLastRow < lastRowBytes) {
                lastRowBytes = tightLastRow;
            }
        }
    }
    const UINT64 minRequiredBytes = (totalRows - 1ull) * rowPitch + lastRowBytes;
    const UINT64 srcAvail = srcBufferWidth - placed.Offset;
    if (srcAvail < minRequiredBytes) {
        return false;
    }
    outCopyBytes = (srcAvail < fullPitchedBytes) ? srcAvail : fullPitchedBytes;
    outAllocBytes = fullPitchedBytes;
    return true;
}

void RetainTransferResourceDedup(
    std::vector<ComPtr<ID3D12Resource>>& retained,
    ID3D12Resource* resource) noexcept
{
    if (!resource) {
        return;
    }
    const size_t n = retained.size();
    const size_t scanStart = (n > 16u) ? (n - 16u) : 0u;
    for (size_t i = n; i > scanStart; --i) {
        if (retained[i - 1u].Get() == resource) {
            return;
        }
    }
    try {
        retained.emplace_back(resource);
    } catch (...) {
    }
}

bool IsEligibleUmaCpuCopySourceHeap(pc_compat::ScarlettResource* srcProxy) noexcept
{
    if (!srcProxy) {
        return false;
    }
    if (srcProxy->IsDefaultHeap()) {
        return true;
    }
    if (!srcProxy->ActiveCpuAddress()) {
        return false;
    }
    D3D12_HEAP_PROPERTIES srcHeap{};
    if (FAILED(srcProxy->GetHeapProperties(&srcHeap, nullptr))) {
        return false;
    }
    if (srcHeap.Type == D3D12_HEAP_TYPE_UPLOAD ||
        srcHeap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD) {
        return true;
    }
    if (srcHeap.Type == D3D12_HEAP_TYPE_CUSTOM &&
        (srcHeap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE ||
         srcHeap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK)) {
        return true;
    }
    return false;
}

bool TryCopyUmaBufferFromCpuSource(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    ID3D12Resource* dest,
    UINT64 destOffset,
    ID3D12Resource* source,
    UINT64 sourceOffset,
    UINT64 bytes,
    HRESULT& outHr) noexcept
{
    outHr = S_OK;
    if (!self || self->closed || !self->desktop || !dest || !source || bytes == 0ull || dest == source) {
        return false;
    }
    if (!TranslatedOnlyModeEnabled() || !ScarlettGraphicsMockEnabled()) {
        return false;
    }
    pc_compat::ScarlettResource* const srcProxy = pc_compat::ScarlettResource::TryFromResource(source);
    pc_compat::ScarlettResource* const dstProxy = pc_compat::ScarlettResource::TryFromResource(dest);
    if (!IsEligibleUmaCpuCopySourceHeap(srcProxy)) {
        g_umaCopySyncTelemetry.bufRejProxy.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    ID3D12Resource* const srcNativeMat = srcProxy->NativeResourceIfMaterialized();
    ID3D12Resource* const dstNative = pc_compat::ScarlettResource::Unwrap(dest);
    if (!dstNative || (srcNativeMat && dstNative == srcNativeMat)) {
        g_umaCopySyncTelemetry.bufRejDesc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    if (srcNativeMat &&
        pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(srcNativeMat, sourceOffset, bytes)) {
        g_umaCopySyncTelemetry.bufRejGpuWr.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    // A copy from a DEFAULT heap buffer into a READBACK heap buffer is a GPU->CPU readback
    // (e.g., auto-exposure luminance/histogram or GPU counters); never hijack it with stale CPU bytes.
    if (srcProxy->IsDefaultHeap()) {
        D3D12_HEAP_PROPERTIES dstHeapCheck{};
        if (SUCCEEDED(dstNative->GetHeapProperties(&dstHeapCheck, nullptr)) &&
            dstHeapCheck.Type == D3D12_HEAP_TYPE_READBACK) {
            g_umaCopySyncTelemetry.bufRejGpuWr.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
    }
    const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
    const D3D12_RESOURCE_DESC srcDesc = srcNativeMat ? srcNativeMat->GetDesc() : srcProxy->ScarlettDesc();
    if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        destOffset > dstDesc.Width || sourceOffset > srcDesc.Width ||
        bytes > dstDesc.Width - destOffset || bytes > srcDesc.Width - sourceOffset) {
        g_umaCopySyncTelemetry.bufRejDesc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    void* const rawSrcCpu = srcProxy->ActiveCpuAddress();
    const UINT64 srcCpuBytes = srcProxy->ActiveCpuBytes();
    if (!rawSrcCpu || sourceOffset > srcCpuBytes || bytes > srcCpuBytes - sourceOffset) {
        g_umaCopySyncTelemetry.bufRejCpuBnd.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const UINT64 rawSrcAddr = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(rawSrcCpu));
    if (!IsScarlettUmaRangeAccessible(rawSrcAddr, sourceOffset, bytes, /*needWrite=*/false)) {
        g_umaCopySyncTelemetry.bufRejCpuAcc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    ID3D12Device* device = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> fallbackDev;
    if (!device && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
        device = fallbackDev.Get();
    }
    if (!device) {
        g_umaCopySyncTelemetry.bufRejStage.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    ComPtr<ID3D12Resource> stagingRes;
    std::byte* stagingPtr = nullptr;
    UINT64 stagingOffset = 0ull;
    bool needsUnmap = false;
    if (!UmaCopyStagingPool::Instance().AcquireSlice(
            device, bytes, 16ull, true, stagingRes, stagingPtr, stagingOffset, needsUnmap) ||
        !stagingRes || !stagingPtr) {
        g_umaCopySyncTelemetry.bufRejStage.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const bool copiedToStaging = CopyFromScarlettUmaCpu(stagingPtr, rawSrcAddr, sourceOffset, bytes);
    if (needsUnmap) {
        const D3D12_RANGE writtenRange{0, copiedToStaging ? static_cast<SIZE_T>(bytes) : 0u};
        stagingRes->Unmap(0u, &writtenRange);
    }
    if (!copiedToStaging) {
        g_umaCopySyncTelemetry.bufRejCpuAcc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    CommonCopyBarrierContext barrierCtx{};
    barrierCtx.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                             D3D12_RESOURCE_STATE_COPY_DEST, side,
                             self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
    if (barrierCtx.count > 0u) {
        CommonCopyBarrierContext::PreSync(self->desktop.Get(), dstNative, false, &barrierCtx);
    }
    self->desktop->CopyBufferRegion(dstNative, destOffset, stagingRes.Get(), stagingOffset, bytes);
    barrierCtx.Restore(self->desktop.Get());
    RetainTransferResourceDedup(self->transferResources, dstNative);
    RetainTransferResourceDedup(self->transferResources, stagingRes.Get());

    g_umaCopySyncTelemetry.bufCpuSrc.fetch_add(1ull, std::memory_order_relaxed);
    g_umaCopySyncTelemetry.cpuBytes.fetch_add(bytes, std::memory_order_relaxed);

    bool dstAllowCpuMirror = dstProxy && dstProxy->IsDefaultHeap();
    if (dstProxy && !dstAllowCpuMirror) {
        D3D12_HEAP_PROPERTIES dstHeapProps{};
        if (SUCCEEDED(dstNative->GetHeapProperties(&dstHeapProps, nullptr)) &&
            dstHeapProps.Type == D3D12_HEAP_TYPE_READBACK) {
            dstAllowCpuMirror = true;
        }
    }
    if (dstProxy && dstAllowCpuMirror) {
        void* const rawDstCpu = dstProxy->ActiveCpuAddress();
        const UINT64 dstCpuBytes = dstProxy->ActiveCpuBytes();
        if (rawDstCpu && destOffset <= dstCpuBytes && bytes <= dstCpuBytes - destOffset) {
            const UINT64 rawDstAddr = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(rawDstCpu));
            if (MirrorScarlettUmaCpuToCpu(rawDstAddr, destOffset, rawSrcAddr, sourceOffset, bytes)) {
                dstProxy->MarkCpuDirty();
                ++self->cpuCopyMutationEpoch;
                g_umaCopySyncTelemetry.bufDstMirror.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
    }

    outHr = S_OK;
    return true;
}

bool TryStageUmaPlacedTextureSource(
    ScarlettCommandList* self,
    const D3D12_TEXTURE_COPY_LOCATION& rawSrcLoc,
    D3D12_TEXTURE_COPY_LOCATION& outStagedLoc,
    ComPtr<ID3D12Resource>& outStagingKeepAlive) noexcept
{
    outStagedLoc = rawSrcLoc;
    outStagingKeepAlive.Reset();
    if (!self || self->closed || !self->desktop ||
        rawSrcLoc.Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT || !rawSrcLoc.pResource) {
        return false;
    }
    if (!TranslatedOnlyModeEnabled() || !ScarlettGraphicsMockEnabled()) {
        return false;
    }
    pc_compat::ScarlettResource* const srcProxy = pc_compat::ScarlettResource::TryFromResource(rawSrcLoc.pResource);
    if (!IsEligibleUmaCpuCopySourceHeap(srcProxy)) {
        g_umaCopySyncTelemetry.texPlacedRejProxy.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    ID3D12Resource* const srcNativeMat = srcProxy->NativeResourceIfMaterialized();
    const D3D12_RESOURCE_DESC srcDesc = srcNativeMat ? srcNativeMat->GetDesc() : srcProxy->ScarlettDesc();
    if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        g_umaCopySyncTelemetry.texPlacedRejDesc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    UINT64 copyBytes = 0ull;
    UINT64 allocBytes = 0ull;
    if (!ComputePlacedFootprintCopySpan(rawSrcLoc.PlacedFootprint, srcDesc.Width, copyBytes, allocBytes) ||
        copyBytes == 0ull || allocBytes == 0ull) {
        g_umaCopySyncTelemetry.texPlacedRejDesc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const UINT64 srcOffset = rawSrcLoc.PlacedFootprint.Offset;
    if (srcNativeMat &&
        pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(srcNativeMat, srcOffset, copyBytes)) {
        g_umaCopySyncTelemetry.texPlacedRejGpuWr.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    void* const rawSrcCpu = srcProxy->ActiveCpuAddress();
    const UINT64 srcCpuBytes = srcProxy->ActiveCpuBytes();
    if (!rawSrcCpu || srcOffset > srcCpuBytes || copyBytes > srcCpuBytes - srcOffset) {
        g_umaCopySyncTelemetry.texPlacedRejCpuBnd.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const UINT64 rawSrcAddr = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(rawSrcCpu));
    if (!IsScarlettUmaRangeAccessible(rawSrcAddr, srcOffset, copyBytes, /*needWrite=*/false)) {
        g_umaCopySyncTelemetry.texPlacedRejCpuAcc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    ID3D12Device* device = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> fallbackDev;
    if (!device && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
        device = fallbackDev.Get();
    }
    if (!device) {
        g_umaCopySyncTelemetry.texPlacedRejStage.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    std::byte* stagingPtr = nullptr;
    UINT64 stagingOffset = 0ull;
    bool needsUnmap = false;
    if (!UmaCopyStagingPool::Instance().AcquireSlice(
            device, allocBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, false,
            outStagingKeepAlive, stagingPtr, stagingOffset, needsUnmap) ||
        !outStagingKeepAlive || !stagingPtr) {
        g_umaCopySyncTelemetry.texPlacedRejStage.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const bool copied = CopyFromScarlettUmaCpu(stagingPtr, rawSrcAddr, srcOffset, copyBytes);
    if (copied && allocBytes > copyBytes) {
        std::memset(stagingPtr + copyBytes, 0, static_cast<size_t>(allocBytes - copyBytes));
    }
    if (needsUnmap) {
        const D3D12_RANGE writtenRange{0, copied ? static_cast<SIZE_T>(allocBytes) : 0u};
        outStagingKeepAlive->Unmap(0u, &writtenRange);
    }
    if (!copied) {
        outStagingKeepAlive.Reset();
        g_umaCopySyncTelemetry.texPlacedRejCpuAcc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    outStagedLoc = rawSrcLoc;
    outStagedLoc.pResource = outStagingKeepAlive.Get();
    outStagedLoc.PlacedFootprint.Offset = stagingOffset;
    g_umaCopySyncTelemetry.texCpuSrc.fetch_add(1ull, std::memory_order_relaxed);
    g_umaCopySyncTelemetry.cpuBytes.fetch_add(copyBytes, std::memory_order_relaxed);
    return true;
}

__declspec(noinline) void ResourceBarrierSlowPath(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    UINT numBarriers,
    const D3D12_RESOURCE_BARRIER* barriers,
    void* caller) noexcept
{
    const size_t beforeRetained = self->transferResources.size();
    const auto rollback = [&](HRESULT hr) noexcept {
        self->transferResources.resize(beforeRetained);
        if (side) {
            side->ClearPerResetCaches();
        }
        self->RecordFailure("ResourceBarrierX", 0xD0, caller, hr, numBarriers);
    };

    constexpr size_t kStackBarrierCap = 32u;
    D3D12_RESOURCE_BARRIER stackTranslated[kStackBarrierCap];
    std::vector<D3D12_RESOURCE_BARRIER> heapTranslated;
    D3D12_RESOURCE_BARRIER* outBuf = stackTranslated;
    if (numBarriers > kStackBarrierCap) {
        try {
            heapTranslated.resize(numBarriers);
        } catch (const std::bad_alloc&) {
            rollback(E_OUTOFMEMORY);
            return;
        }
        outBuf = heapTranslated.data();
    }

    ID3D12Device* expectedDevice = self->cachedDesktopDevice.Get();
    const bool trustRecentRetainedDevice = (expectedDevice != nullptr);
    ComPtr<ID3D12Device> fetchedListDevice;
    ComPtr<IUnknown> expectedDeviceIdentity;
    const D3D12_COMMAND_LIST_TYPE listType =
        side ? GetCachedListTypeFromSide(self, *side) : GetCachedListType(self);
    size_t outCount = 0u;
    bool addedGlobalUavForCommonInvariant = false;

    for (UINT i = 0u; i < numBarriers; ++i) {
        D3D12_RESOURCE_BARRIER barrier = barriers[i];
        const size_t beforeItem = self->transferResources.size();
        HRESULT hr = E_INVALIDARG;
        BarrierTranslateStatus status = BarrierTranslateStatus::Error;
        switch (barrier.Type) {
        case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
            status = TranslateBarrierResourceFast(
                self, side, barrier.Transition.pResource, false,
                expectedDevice, fetchedListDevice, expectedDeviceIdentity,
                trustRecentRetainedDevice, hr);
            break;
        case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
            status = TranslateBarrierResourceFast(
                self, side, barrier.Aliasing.pResourceBefore, true,
                expectedDevice, fetchedListDevice, expectedDeviceIdentity,
                trustRecentRetainedDevice, hr);
            if (status == BarrierTranslateStatus::Keep) {
                status = TranslateBarrierResourceFast(
                    self, side, barrier.Aliasing.pResourceAfter, true,
                    expectedDevice, fetchedListDevice, expectedDeviceIdentity,
                    trustRecentRetainedDevice, hr);
            }
            break;
        case D3D12_RESOURCE_BARRIER_TYPE_UAV:
            if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
                continue;
            }
            status = TranslateBarrierResourceFast(
                self, side, barrier.UAV.pResource, true,
                expectedDevice, fetchedListDevice, expectedDeviceIdentity,
                trustRecentRetainedDevice, hr);
            break;
        default:
            hr = E_INVALIDARG;
            status = BarrierTranslateStatus::Error;
            break;
        }
        if (status == BarrierTranslateStatus::Error) {
            rollback(hr);
            return;
        }
        if (status == BarrierTranslateStatus::SkipLazy) {
            self->transferResources.resize(beforeItem);
            continue;
        }
        if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            const TransitionBarrierAction action =
                ClassifyAndSanitizeTransitionBarrier(side, barrier.Transition.pResource, listType, barrier);
            if (action == TransitionBarrierAction::Skip) {
                continue;
            }
            if (action == TransitionBarrierAction::ConvertToTargetedUav) {
                if (listType != D3D12_COMMAND_LIST_TYPE_COPY) {
                    D3D12_RESOURCE_BARRIER uavBarrier{};
                    uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                    uavBarrier.UAV.pResource = barrier.Transition.pResource;
                    outBuf[outCount++] = uavBarrier;
                }
                GetTelemetryCollector().IncBarriers();
                continue;
            }
            if (action == TransitionBarrierAction::ConvertToGlobalUav) {
                if (!addedGlobalUavForCommonInvariant &&
                    listType != D3D12_COMMAND_LIST_TYPE_COPY) {
                    D3D12_RESOURCE_BARRIER uavBarrier{};
                    uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                    uavBarrier.UAV.pResource = nullptr;
                    outBuf[outCount++] = uavBarrier;
                    addedGlobalUavForCommonInvariant = true;
                }
                GetTelemetryCollector().IncBarriers();
                continue;
            }
        } else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            if (barrier.UAV.pResource != nullptr &&
                IsUploadOrReadbackHeapResource(barrier.UAV.pResource, side)) {
                continue;
            }
        } else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        }
        outBuf[outCount++] = barrier;
    }
    if (outCount == 0u) {
        return;
    }
    if (side) {
        for (size_t i = 0u; i < outCount; ++i) {
            EnqueueNativeBarrier(self, *side, outBuf[i]);
        }
    } else {
        for (size_t i = 0u; i < outCount; ++i) {
            const auto& b = outBuf[i];
            if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                self->NotifyIndirectClampBarrierOrWrite(b.Transition.pResource);
            } else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
                self->NotifyIndirectClampBarrierOrWrite(b.UAV.pResource);
            } else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
                self->NotifyIndirectClampBarrierOrWrite(nullptr);
            }
        }
        self->desktop->ResourceBarrier(static_cast<UINT>(outCount), outBuf);
    }
}

void AppendCloseFailLogLine(const char* msg, int len) noexcept
{
    if (!msg || len <= 0) {
        return;
    }
    OutputDebugStringA(msg);
    wchar_t telPath[MAX_PATH]{};
    const DWORD tlen = GetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", telPath, MAX_PATH - 20u);
    if (tlen > 0u && tlen < MAX_PATH - 20u) {
        wchar_t failPath[MAX_PATH]{};
        std::swprintf(failPath, MAX_PATH, L"%ls.close_fail.txt", telPath);
        HANDLE fh = CreateFileW(failPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fh != INVALID_HANDLE_VALUE) {
            DWORD written = 0u;
            WriteFile(fh, msg, static_cast<DWORD>(len), &written, nullptr);
            CloseHandle(fh);
        }
    }
}

HRESULT RetainClearResourceFast(
    pc_compat::ScarlettClearResources& retained,
    CommandListCoreSideState* side,
    ID3D12Resource* resource) noexcept
{
    auto* const meta = side ? side->FindVerifiedResource(resource) : nullptr;
    if (meta && meta->retainedInClear) {
        return S_OK;
    }
    for (auto it = retained.rbegin(); it != retained.rend(); ++it) {
        if (it->Get() == resource) {
            if (meta) {
                meta->retainedInClear = true;
            }
            if (side) {
                side->dirtyFlags |= kDirtyClearRes;
            }
            return S_OK;
        }
    }
    try {
        retained.emplace_back(resource);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    if (meta) {
        meta->retainedInClear = true;
    }
    if (side) {
        side->dirtyFlags |= kDirtyClearRes;
    }
    return S_OK;
}

} // namespace

std::span<const pc_compat::PlacedBufferReadback> RecordedPlacedBufferReadbacks(
    const ScarlettCommandList* list) noexcept
{
    auto* const side = FindSideState(list);
    if (side) {
        if (auto token = side->TakeDeferredOpenToken()) {
            if (token->CloseIfStillOpen()) {
                g_openListOptTelemetry.closedByExec.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
    }
    return side ? std::span<const pc_compat::PlacedBufferReadback>(side->placedBufferReadbacks)
                : std::span<const pc_compat::PlacedBufferReadback>{};
}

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

void FlushInProcessTelemetryNow(bool isExit) noexcept
{
    GetTelemetryCollector().Flush(isExit);
    if (isExit) {
        DetachCmdListGpuActivePoolsOnExit();
    }
}

void* ScarlettCommandList::Alloc40BitScratchBlock(SIZE_T sizeBytes) noexcept
{
    constexpr UINT64 kXbox40BitMaxEnd = 0x000000FFFFFFFFFFull;
    using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
    static VirtualAlloc2Fn s_virtualAlloc2 = []() noexcept -> VirtualAlloc2Fn {
        HMODULE hKb = GetModuleHandleW(L"KernelBase.dll");
        if (!hKb) {
            hKb = LoadLibraryW(L"KernelBase.dll");
        }
        return hKb ? reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(hKb, "VirtualAlloc2")) : nullptr;
    }();
    if (s_virtualAlloc2) {
        MEM_ADDRESS_REQUIREMENTS req{};
        req.LowestStartingAddress = nullptr;
        req.HighestEndingAddress = reinterpret_cast<PVOID>(static_cast<UINT_PTR>(kXbox40BitMaxEnd));
        req.Alignment = 0;
        MEM_EXTENDED_PARAMETER ext{};
        ext.Type = MemExtendedParameterAddressRequirements;
        ext.Pointer = &req;
        if (void* p = s_virtualAlloc2(GetCurrentProcess(), nullptr, sizeBytes,
                                      MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, &ext, 1u)) {
            return p;
        }
    }
    return VirtualAlloc(nullptr, sizeBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

void* STDMETHODCALLTYPE ScarlettCommandList::AllocateCommandBufferMemoryX(
    ScarlettCommandList* self, UINT sizeInBytes, UINT alignment)
{
    if (!self) {
        return nullptr;
    }
    if (!ScarlettGraphicsMockEnabled()) {
        self->RecordFailure("AllocateCommandBufferMemoryX", 0x4A0, _ReturnAddress(), E_NOTIMPL,
                            sizeInBytes, alignment);
        return nullptr;
    }
    if (self->closed) {
        self->RecordFailure("AllocateCommandBufferMemoryX", 0x4A0, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            sizeInBytes, alignment);
        return nullptr;
    }
    const SIZE_T reqSize = sizeInBytes ? static_cast<SIZE_T>(sizeInBytes) : 16u;
    SIZE_T reqAlign = alignment > 16u ? static_cast<SIZE_T>(alignment) : 16u;
    if ((reqAlign & (reqAlign - 1u)) != 0u) {
        SIZE_T p2 = 16u;
        while (p2 < reqAlign && p2 < 65536u) {
            p2 <<= 1u;
        }
        reqAlign = p2;
    }
    if (reqAlign > 65536u) {
        reqAlign = 65536u;
    }
    auto alignUp = [](SIZE_T val, SIZE_T align) noexcept -> SIZE_T {
        return (val + (align - 1u)) & ~(align - 1u);
    };
    for (auto& blk : self->scratchArenaBlocks) {
        const SIZE_T aligned = alignUp(blk.cursor, reqAlign);
        if (aligned <= blk.capacity && reqSize <= blk.capacity - aligned) {
            blk.cursor = aligned + reqSize;
            MarkListDirty(self, kDirtyScratchArena);
            void* ptr = static_cast<std::byte*>(blk.base) + aligned;
            std::memset(ptr, 0, reqSize);
            return ptr;
        }
    }
    const SIZE_T allocSize = alignUp((std::max)(reqSize + reqAlign, static_cast<SIZE_T>(65536u)), 65536u);
    void* mem = Alloc40BitScratchBlock(allocSize);
    if (!mem) {
        self->RecordFailure("AllocateCommandBufferMemoryX", 0x4A0, _ReturnAddress(), E_OUTOFMEMORY,
                            sizeInBytes, alignment);
        return nullptr;
    }
    try {
        self->scratchArenaBlocks.push_back(ScratchArenaBlock{mem, allocSize, reqSize});
        MarkListDirty(self, kDirtyScratchArena);
    } catch (const std::bad_alloc&) {
        VirtualFree(mem, 0, MEM_RELEASE);
        self->RecordFailure("AllocateCommandBufferMemoryX", 0x4A0, _ReturnAddress(), E_OUTOFMEMORY,
                            sizeInBytes, alignment);
        return nullptr;
    }
    static std::atomic<uint64_t> s_scratchTrace{0};
    if (ShouldEmitHotDebugTrace() && pc_compat::ShouldSampleHotTrace(s_scratchTrace, false)) {
        pc_compat::Trace("[pc_compat] Scarlett slot 0x4A0 scratch alloc list=%p size=%u align=%u ptr=%p arenaBlocks=%zu",
                         self, sizeInBytes, alignment, mem, self->scratchArenaBlocks.size());
    }
    return mem;
}

void ScarlettCommandList::TraceIdentity(const char* event) const noexcept
{
    if (ShouldEmitHotDebugTrace() && IsTraceListIdentityEnabledFast()) {
        pc_compat::Trace("[pc_compat] Scarlett list identity %s list=%p vtable=%p native=%p rec=%llu",
                         event, this, stream.Prefix().vtable, desktop.Get(), recordingGeneration);
    }
}

void ScarlettCommandList::RecordFailure(const char* opName, UINT slot, void* caller, HRESULT hr,
                                        UINT64 arg0, UINT64 arg1, UINT64 arg2) noexcept
{
    if (FAILED(hr) && SUCCEEDED(recordingStatus)) {
        recordingStatus = hr;
        GetTelemetryCollector().IncRecordingFailures(slot, hr);
        const UINT_PTR rva = ResolveCallerRva(caller);
        const char* const safeOp = (opName && opName[0] != '\0') ? opName : "unknown";
        if (CommandListCoreSideState* const side = GetOrCreateSideState(this)) {
            std::snprintf(side->firstFailureOp, sizeof(side->firstFailureOp), "%s", safeOp);
            side->firstFailureSlot = slot;
            side->firstFailureRva = rva;
            side->firstFailureHr = hr;
        }
        static std::atomic<uint32_t> s_recFailLogCount{0u};
        const uint32_t failIdx = s_recFailLogCount.fetch_add(1u, std::memory_order_relaxed);
        if (failIdx < 16u) {
            HRESULT removedReason = S_OK;
            ComPtr<ID3D12Device> dev;
            if (cachedDesktopDevice) {
                dev = cachedDesktopDevice;
            } else if (desktop) {
                static_cast<void>(desktop->GetDevice(IID_PPV_ARGS(dev.GetAddressOf())));
            }
            if (dev) {
                removedReason = dev->GetDeviceRemovedReason();
            }
            char msg[512]{};
            const int n = std::snprintf(
                msg, sizeof(msg),
                "[pc_compat][record_failure] #%u tid=%lu op=%s slot=0x%X rva=0x%llX "
                "hr=0x%08lX devRemoved=0x%08lX list=%p recGen=%llu pso=%p "
                "args=0x%llX,0x%llX,0x%llX\r\n",
                static_cast<unsigned>(failIdx + 1u),
                static_cast<unsigned long>(GetCurrentThreadId()),
                safeOp, slot, static_cast<unsigned long long>(rva),
                static_cast<DWORD>(hr), static_cast<DWORD>(removedReason),
                static_cast<void*>(this), static_cast<unsigned long long>(recordingGeneration),
                graphicsPipelineIdentity,
                static_cast<unsigned long long>(arg0),
                static_cast<unsigned long long>(arg1),
                static_cast<unsigned long long>(arg2));
            AppendCloseFailLogLine(msg, n);
        }
        if (ShouldEmitHotDebugTrace()) {
            pc_compat::Trace("[pc_compat] Scarlett recording first failure op=%s slot=0x%X list=%p rec=%llu "
                             "pso=%p rva=0x%llX args=0x%llX,0x%llX,0x%llX -> 0x%08lX",
                             safeOp, slot, this, recordingGeneration, graphicsPipelineIdentity,
                             static_cast<unsigned long long>(rva),
                             static_cast<unsigned long long>(arg0),
                             static_cast<unsigned long long>(arg1),
                             static_cast<unsigned long long>(arg2),
                             static_cast<DWORD>(hr));
        }
    }
}

class ScarlettCommandListExternalPassNotifier final : public pc_compat::IScarlettExternalPassNotifier {
public:
    explicit ScarlettCommandListExternalPassNotifier(ScarlettCommandList* owner) noexcept
        : owner_(owner)
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) noexcept override
    {
        return ScarlettCommandList::QueryInterface(owner_, riid, ppv);
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return ScarlettCommandList::AddRef(owner_);
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        return ScarlettCommandList::Release(owner_);
    }

    void STDMETHODCALLTYPE OnBeforeExternalNativeCompute() noexcept override
    {
        if (!owner_) {
            return;
        }
        PrepareWorkAndMarkDirty(owner_, kDirtyDrawOrIndirect | kDirtyTransfers);
        if (owner_->desktop && !owner_->closed) {
            pc_compat::FlushTranslatedOutputBarriersForDesktopList(owner_->desktop.Get());
            FlushPendingBarriersIfAny(owner_);
        }
    }

    void STDMETHODCALLTYPE OnAfterExternalNativeCompute() noexcept override
    {
        if (!owner_) {
            return;
        }
        owner_->computeRecording.InvalidateDesktopPipeline();
        owner_->activeDesktopGraphicsRoot = nullptr;
        owner_->desktopGraphicsRootClobbered = true;
        if (owner_->activeDesktopDescriptorHeapCount > 0u && owner_->desktop) {
            owner_->desktop->SetDescriptorHeaps(
                owner_->activeDesktopDescriptorHeapCount,
                owner_->activeDesktopDescriptorHeaps.data());
        }
    }

    void STDMETHODCALLTYPE OnExternalUpscaleOutput(
        ID3D12Resource* colorIn,
        ID3D12Resource* outputOut,
        DXGI_FORMAT outputFmt,
        UINT outW,
        UINT outH,
        ID3D12Resource* keepAliveScratch) noexcept override
    {
        if (!owner_) {
            return;
        }
        const auto retain = [this](ID3D12Resource* res) noexcept {
            if (!res) {
                return;
            }
            try {
                owner_->clearResources.emplace_back(res);
            } catch (...) {
            }
        };
        retain(colorIn);
        if (outputOut != colorIn) {
            retain(outputOut);
        }
        if (keepAliveScratch != colorIn && keepAliveScratch != outputOut) {
            retain(keepAliveScratch);
        }
        MarkListDirty(owner_, kDirtyClearRes);
        if (outputOut) {
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(outputOut, 0ull, UINT64_MAX);
        }
        if (owner_->activePassShared && outputOut) {
            owner_->activePassShared->RecordExternalUpscaleOutput(colorIn, outputOut, outputFmt, outW, outH);
        }
    }

    BOOL STDMETHODCALLTYPE UsesCommonRestingResourceState() const noexcept override
    {
        return TRUE;
    }

private:
    ScarlettCommandList* owner_ = nullptr;
};

void DestroyExternalPassNotifier(pc_compat::IScarlettExternalPassNotifier* notifier) noexcept
{
    delete static_cast<ScarlettCommandListExternalPassNotifier*>(notifier);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandList::QueryInterface(void* list, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    const auto self = static_cast<ScarlettCommandList*>(list);
    if (IsEqualIID(iid, pc_compat::kScarlettNativeCommandListUnwrapIid)) {
        if (!self || !self->desktop) {
            return E_FAIL;
        }
        FlushPendingBarriersIfAny(self);
        *out = self->desktop.Get();
        self->desktop->AddRef();
        return S_OK;
    }
    if (IsEqualIID(iid, pc_compat::kScarlettExternalPassNotifierIid)) {
        if (!self) {
            return E_FAIL;
        }
        if (!self->externalPassNotifier) {
            self->externalPassNotifier = std::unique_ptr<
                pc_compat::IScarlettExternalPassNotifier,
                ScarlettCommandList::ExternalPassNotifierDeleter>(
                new (std::nothrow) ScarlettCommandListExternalPassNotifier(self),
                &DestroyExternalPassNotifier);
            if (!self->externalPassNotifier) {
                return E_OUTOFMEMORY;
            }
        }
        AddRef(list);
        *out = self->externalPassNotifier.get();
        return S_OK;
    }
    if (!IsEqualIID(iid, __uuidof(IUnknown)) &&
        !IsEqualIID(iid, self->poolView ? __uuidof(ID3D12GraphicsCommandList) : kScarlettGraphicsCommandListIid)) {
        return E_NOINTERFACE;
    }
    AddRef(list);
    *out = list;
    return S_OK;
}

ULONG STDMETHODCALLTYPE ScarlettCommandList::AddRef(void* list)
{
    return static_cast<ScarlettCommandList*>(list)->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG STDMETHODCALLTYPE ScarlettCommandList::Release(void* list)
{
    const auto self = static_cast<ScarlettCommandList*>(list);
    const ULONG remaining = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (!remaining) {
        FlushHeldSubmissionsForCommandList(self);
        self->TraceIdentity("release");
        DestroySideState(self);
        delete self;
    }
    return remaining;
}

HRESULT STDMETHODCALLTYPE ScarlettCommandList::Close(void* list)
{
    const auto self = static_cast<ScarlettCommandList*>(list);
    if (self->closed) {
        return E_FAIL;
    }
    CommandListCoreSideState* side = FindSideState(self);
    const uint32_t dirty = side ? side->dirtyFlags : 0u;
    auto& phase = GetPhaseProfileCounters();
    const bool phaseProfile = IsPhaseProfileEnabledFast();
    const bool mayHaveDraws = (dirty & kDirtyDrawOrIndirect) != 0u;
    const bool mayHaveIa = (dirty & kDirtyIa) != 0u;
    const bool hasVbRegions = mayHaveIa && !self->vertexBufferStaging.regions.empty();
    const bool hasVbRefreshWork = hasVbRegions && HasAnyVbCloseRefreshNeeded(self);

    if (phaseProfile) {
        phase.closeCount.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (hasVbRefreshWork) {
        const UINT64 tRefreshStart = phaseProfile ? QueryPerfNow() : 0ull;
        self->vertexBufferStaging.RefreshBeforeClose();
        if (phaseProfile) {
            const UINT64 tRefreshEnd = QueryPerfNow();
            if (tRefreshEnd >= tRefreshStart) {
                phase.closeRefreshTicks.fetch_add(tRefreshEnd - tRefreshStart, std::memory_order_relaxed);
            }
        }
    }
    if (mayHaveDraws) {
        if (!self->checkedUmaTexturesSet.empty()) {
            self->checkedUmaTexturesSet.clear();
        }
        if (!self->checkedUmaTexturesThisList.empty()) {
            ClearVectorCapped(self->checkedUmaTexturesThisList, 32768u);
        }
    }
    if (mayHaveIa) {
        if (!self->stagedIndexSlices.empty()) {
            ClearVectorCapped(self->stagedIndexSlices, 8192u);
        }
        if (hasVbRegions) {
            self->vertexBufferStaging.regions.clear();
        }
        if (self->vertexBufferStaging.pendingVbValidMask != 0u ||
            self->vertexBufferStaging.pendingVbDirtyMask != 0u ||
            self->vertexBufferStaging.hasPendingIb ||
            self->vertexBufferStaging.pendingIbDirty ||
            self->vertexBufferStaging.pendingIbUnbindRequested) {
            self->vertexBufferStaging.ClearPendingIaState();
        }
    }
    // Flush any pending barriers (either recorded earlier or enqueued by G-Buffer flushing) before native Close().
    if (self->desktop) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    if (!side && g_listsWithPendingBarriers.load(std::memory_order_relaxed) != 0u) {
        side = FindSideState(self);
    }
    if (side && (side->pendingBarrierCount > 0u || side->pendingRegistered)) {
        FlushPendingBarriersLocked(self, *side);
    }
    self->FinalizeTranslatedIndirectScratch();
    if (self->slotMemoryUsedInList && self->translatedPageDirectory && self->desktop &&
        SUCCEEDED(self->recordingStatus)) {
        const D3D12_COMMAND_LIST_TYPE listType = self->desktop->GetType();
        if (listType == D3D12_COMMAND_LIST_TYPE_DIRECT ||
            listType == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
            const UINT64 curFrame = self->activePassShared
                ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
                : 0ull;
            static std::atomic<UINT64> s_lastFaultReadbackFrame{0ull};
            UINT64 prevFrame = s_lastFaultReadbackFrame.load(std::memory_order_relaxed);
            if (curFrame == 0ull || (prevFrame != curFrame &&
                s_lastFaultReadbackFrame.compare_exchange_strong(
                    prevFrame, curFrame, std::memory_order_acq_rel, std::memory_order_relaxed))) {
                D3D12_RESOURCE_STATES faultState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                (void)self->translatedPageDirectory->RecordFaultReadbackAndClear(
                    self->desktop.Get(), &faultState);
                self->slotMemoryFaultState = faultState;
            }
        }
        self->slotMemoryUsedInList = false;
    }
    if (side && side->activeQueryPool && side->activeQuerySlot != UINT32_MAX &&
        !side->activeQueryResolved && SUCCEEDED(self->recordingStatus) &&
        !g_cmdListGpuActiveShuttingDown.load(std::memory_order_acquire)) {
        const bool hasWork = (dirty & kDirtyDrawOrIndirect) != 0u;
        const bool is3dList =
            self->recordedGBufferDraws > 0u ||
            (self->execProbeFlags & (1u << 3u)) != 0u ||
            (hasWork && self->activePassShared &&
             (self->activePassShared->HasGBufferGeometryThisFrame() ||
              self->activePassShared->deferredPassThisFrame.load(std::memory_order_relaxed) ||
              self->activePassShared->translated3dDrawsThisFrame.load(std::memory_order_relaxed) > 0u));
        if (is3dList) {
            const CmdListGpuActivePool* pool = side->activeQueryPool;
            if (!pool->failed && pool->queryHeap && pool->readback) {
                const UINT baseQuery = side->activeQuerySlot * 2u;
                self->desktop->EndQuery(pool->queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, baseQuery + 1u);
                self->desktop->ResolveQueryData(
                    pool->queryHeap.Get(),
                    D3D12_QUERY_TYPE_TIMESTAMP,
                    baseQuery,
                    2u,
                    pool->readback.Get(),
                    static_cast<UINT64>(baseQuery) * sizeof(UINT64));
                side->activeQueryResolved = true;
            }
        }
    }
    HRESULT hr = S_OK;
    bool keptNativeOpen = false;
    if (IsKeepNewCmdListOpenEnabled() &&
        self->recordingGeneration == 1u &&
        SUCCEEDED(self->recordingStatus) &&
        dirty == 0u &&
        self->desktop != nullptr &&
        self->allocator != nullptr &&
        self->recordedClearDraws == 0u &&
        self->recordedGBufferDraws == 0u &&
        self->recordedActiveUiDraws == 0u &&
        self->recordedActiveBlitDraws == 0u &&
        !self->hasFrameWrites &&
        !self->timestamps.HasTimestamps() &&
        self->recentOpTotal == 0u &&
        self->activeDesktopDescriptorHeapCount == 0u &&
        self->graphicsPipelineIdentity == nullptr &&
        self->lastBoundTitleRoot == nullptr &&
        self->boundDescriptorHeaps.empty() &&
        self->transferResources.empty() &&
        self->clearResources.empty() &&
        self->indexBufferUploads.empty() &&
        self->deferredCompletionWrites.empty() &&
        !self->hasLastViewport &&
        !self->hasLastScissor &&
        self->topology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED &&
        !self->lastPipelineWasCompute &&
        (!side || (side->pendingBarrierCount == 0u && !side->pendingRegistered &&
                   !side->activeQueryResolved && side->activeQuerySlot == UINT32_MAX))) {
        std::span<const std::uint32_t> emptyPackets;
        if (self->stream.Recorded(emptyPackets) && emptyPackets.empty()) {
            CommandListCoreSideState* const openSide = side ? side : GetOrCreateSideState(self);
            if (openSide) {
                const D3D12_COMMAND_LIST_TYPE listType = GetCachedListTypeFromSide(self, *openSide);
                pc_compat::ScarlettCommandAllocator::NoteCommandListType(self->allocator.Get(), listType);
                ID3D12CommandAllocator* const nativeAlloc =
                    pc_compat::ScarlettCommandAllocator::Unwrap(self->allocator.Get());
                if (nativeAlloc) {
                    try {
                        auto token = std::make_shared<pc_compat::ScarlettDeferredOpenToken>();
                        token->nativeList = self->desktop;
                        token->nativeAllocator = nativeAlloc;
                        token->open = true;
                        if (pc_compat::ScarlettCommandAllocator::TryRegisterDeferredOpen(self->allocator.Get(), token)) {
                            openSide->SetDeferredOpenToken(std::move(token));
                            keptNativeOpen = true;
                            g_openListOptTelemetry.keptOpen.fetch_add(1ull, std::memory_order_relaxed);
                        }
                    } catch (...) {
                        keptNativeOpen = false;
                    }
                }
            }
        }
    }
    if (keptNativeOpen) {
        hr = S_OK;
    } else if (phaseProfile) {
        const UINT64 tCloseStart = QueryPerfNow();
        hr = self->desktop->Close();
        const UINT64 tCloseEnd = QueryPerfNow();
        if (tCloseEnd >= tCloseStart) {
            phase.closeNativeTicks.fetch_add(tCloseEnd - tCloseStart, std::memory_order_relaxed);
        }
    } else {
        hr = self->desktop->Close();
    }
    self->closed = SUCCEEDED(hr);
    if (FAILED(hr) || FAILED(self->recordingStatus)) {
        static std::atomic<uint32_t> s_closeFailLogCount{0u};
        const uint32_t failIdx = s_closeFailLogCount.fetch_add(1u, std::memory_order_relaxed);
        if (failIdx < 8u) {
            HRESULT removedReason = S_OK;
            ComPtr<ID3D12Device> dev;
            if (self->cachedDesktopDevice) {
                dev = self->cachedDesktopDevice;
            } else if (self->desktop) {
                static_cast<void>(self->desktop->GetDevice(IID_PPV_ARGS(dev.GetAddressOf())));
            }
            if (dev) {
                removedReason = dev->GetDeviceRemovedReason();
            }
            MEMORYSTATUSEX mem{};
            mem.dwLength = sizeof(mem);
            const BOOL memOk = GlobalMemoryStatusEx(&mem);
            const double availPhysMB = memOk ? (static_cast<double>(mem.ullAvailPhys) / (1024.0 * 1024.0)) : -1.0;
            const double availPageMB = memOk ? (static_cast<double>(mem.ullAvailPageFile) / (1024.0 * 1024.0)) : -1.0;
            const double totalPageMB = memOk ? (static_cast<double>(mem.ullTotalPageFile) / (1024.0 * 1024.0)) : -1.0;
            double dxgiUsageMB = -1.0;
            double dxgiBudgetMB = -1.0;
            double dxgiNonLocalMB = -1.0;
            double srvTexMB = -1.0;
            double umaL1MB = -1.0;
            double stagingMB = -1.0;
            if (auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
                budget->RefreshMemoryInfo(true);
                const auto snap = budget->SnapshotStats();
                dxgiUsageMB = static_cast<double>(snap.dxgiLocalUsageBytes) / (1024.0 * 1024.0);
                dxgiBudgetMB = static_cast<double>(snap.dxgiLocalBudgetBytes) / (1024.0 * 1024.0);
                dxgiNonLocalMB = static_cast<double>(snap.dxgiNonLocalUsageBytes) / (1024.0 * 1024.0);
                srvTexMB = static_cast<double>(snap.liveSrvTexL1Bytes) / (1024.0 * 1024.0);
                umaL1MB = static_cast<double>(snap.liveUmaL1Bytes) / (1024.0 * 1024.0);
                stagingMB = static_cast<double>(snap.liveStagingL0Bytes) / (1024.0 * 1024.0);
            }
            const char* const firstFailOp =
                (side && side->firstFailureOp[0] != '\0') ? side->firstFailureOp : "none";
            const UINT firstFailSlot = side ? side->firstFailureSlot : 0u;
            const UINT_PTR firstFailRva = side ? side->firstFailureRva : 0u;
            const HRESULT firstFailHr = side ? side->firstFailureHr : S_OK;
            char msg[1024]{};
            const int n = std::snprintf(
                msg, sizeof(msg),
                "[pc_compat][close_failure] #%u tid=%lu list=%p hr=0x%08lX recStatus=0x%08lX "
                "devRemoved=0x%08lX firstFail=%s@0x%X(rva=0x%llX,hr=0x%08lX) "
                "recGen=%llu gbDraws=%u clrDraws=%u "
                "dxgi=%.1f/%.1fMB nonLocal=%.1fMB srvTex=%.1fMB umaL1=%.1fMB stg=%.1fMB "
                "availPhys=%.0fMB availPage=%.0f/%.0fMB\r\n",
                static_cast<unsigned>(failIdx + 1u), static_cast<unsigned long>(GetCurrentThreadId()),
                static_cast<void*>(self), static_cast<DWORD>(hr), static_cast<DWORD>(self->recordingStatus),
                static_cast<DWORD>(removedReason),
                firstFailOp, firstFailSlot, static_cast<unsigned long long>(firstFailRva),
                static_cast<DWORD>(firstFailHr),
                static_cast<unsigned long long>(self->recordingGeneration),
                self->recordedGBufferDraws, self->recordedClearDraws,
                dxgiUsageMB, dxgiBudgetMB, dxgiNonLocalMB, srvTexMB, umaL1MB, stagingMB,
                availPhysMB, availPageMB, totalPageMB);
            AppendCloseFailLogLine(msg, n);
            if (dev && FAILED(removedReason)) {
                DumpDeviceRemovedForensics(dev.Get(), "cmdlist_close_failure");
            }
        }
    }
    GetTelemetryCollector().OnClose(self->activePassShared.get(), FAILED(hr) || FAILED(self->recordingStatus));
    const bool emitHotTrace = ShouldEmitHotDebugTrace();
    if (emitHotTrace) {
        static std::atomic<uint64_t> s_closeTrace{0};
        if (pc_compat::ShouldSampleHotTrace(s_closeTrace, FAILED(hr) || FAILED(self->recordingStatus))) {
            pc_compat::Trace("[pc_compat] Scarlett native Close list=%p native=%p rec=%llu clearDraws=%u hr=0x%08lX recording=0x%08lX",
                self, self->desktop.Get(), self->recordingGeneration, self->recordedClearDraws,
                static_cast<DWORD>(hr), static_cast<DWORD>(self->recordingStatus));
        }
    }
    if (phaseProfile && emitHotTrace) {
        static std::atomic<UINT64> s_phaseTraceCount{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(s_phaseTraceCount, sample)) {
            const double msPerTick = 1000.0 / static_cast<double>(QueryPerfFreqCached());
            pc_compat::Trace(
                "[pc_compat][phase_profile] closes=%llu flush=%.2fms refresh=%.2fms nativeClose=%.2fms "
                "computeDispatches=%llu compute=%.2fms matExtract=%llu(%.2fms) defFlush=%llu(%.2fms) "
                "sweep=%llu(%.2fms) batchFlush=%llu(%.2fms) tryDispatch=%llu(%.2fms) (sample=%llu)",
                static_cast<unsigned long long>(phase.closeCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.closeFlushTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<double>(phase.closeRefreshTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<double>(phase.closeNativeTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(phase.computeDispatchCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.computeDispatchTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(phase.materialExtractCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.materialExtractTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(phase.deferredFlushCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.deferredFlushTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(phase.sweepCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.sweepTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(phase.batchFlushCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.batchFlushTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(phase.tryDispatchCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.tryDispatchTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(sample));
            const auto& fenceProf = pc_compat::GetScarlettFenceWaitProfile();
            pc_compat::Trace(
                "[pc_compat][phase_profile_ext] cbvStage=%llu(%.2fms) srvWrite=%llu(%.2fms) "
                "copyDesc=%llu(%.2fms) execLists=%llu(%.2fms) fenceWait=%llu/%llu(%.2fms) "
                "csmPass=%llu(%.2fms) deferredPass=%llu(%.2fms) (sample=%llu)",
                static_cast<unsigned long long>(phase.cbvStageCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.cbvStageTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(phase.srvWriteCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.srvWriteTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(phase.copyDescCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.copyDescTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(phase.execListsCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.execListsTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(fenceProf.callCount.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(fenceProf.nullEventCount.load(std::memory_order_relaxed)),
                static_cast<double>(fenceProf.ticks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(phase.csmPassCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.csmPassTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(phase.deferredPassCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.deferredPassTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(sample));
        }
    }
    if (emitHotTrace && IsTraceListIdentityEnabledFast()) {
        self->TraceIdentity("close");
    }
    if (FAILED(self->recordingStatus)) {
        if (emitHotTrace) {
            pc_compat::Trace("[pc_compat] Scarlett command list Close -> 0x%08lX after unsupported recording",
                             static_cast<DWORD>(self->recordingStatus));
        }
        return self->recordingStatus;
    }
    return hr;
}

namespace {

// Official GDKX 261000 D3D12XBOX_COMMAND_LIST_RESET_FLAGS bit values (d3d12_xs.h).
constexpr UINT kScarlettResetFlagMinimalState = 1u;
constexpr UINT kScarlettResetFlagDontSyncOnClear = 2u;
constexpr UINT kScarlettResetFlagDontSyncOnCopy = 4u;
constexpr UINT kScarlettResetFlagForceHighPrecisionGuardband = 8u;
constexpr UINT kScarlettResetFlagsKnownMask =
    kScarlettResetFlagMinimalState |
    kScarlettResetFlagDontSyncOnClear |
    kScarlettResetFlagDontSyncOnCopy |
    kScarlettResetFlagForceHighPrecisionGuardband;

HRESULT ResetCommandListWithInitialState(
    ScarlettCommandList* self,
    ID3D12CommandAllocator* allocator,
    ID3D12PipelineState* initialState,
    UINT resetFlags)
{
    if (!self || !allocator || (resetFlags & ~kScarlettResetFlagsKnownMask) != 0u) {
        return E_INVALIDARG;
    }
    if (!self->closed) {
        return E_FAIL;
    }
    FlushHeldSubmissionsForCommandList(self);
    CommandListCoreSideState* const side = FindSideState(self);
    const D3D12_COMMAND_LIST_TYPE listType = side
        ? GetCachedListTypeFromSide(self, *side)
        : (self->desktop ? self->desktop->GetType() : D3D12_COMMAND_LIST_TYPE_DIRECT);
    pc_compat::ScarlettCommandAllocator::NoteCommandListType(allocator, listType);
    ID3D12CommandAllocator* const targetNativeAllocator =
        pc_compat::ScarlettCommandAllocator::Unwrap(allocator);
    HRESULT hr = S_OK;
    bool skippedNativeReset = false;
    if (side) {
        if (auto token = side->TakeDeferredOpenToken()) {
            if (token->ClaimIfMatchingAllocator(targetNativeAllocator)) {
                skippedNativeReset = true;
                g_openListOptTelemetry.resetSkips.fetch_add(1ull, std::memory_order_relaxed);
            } else if (token->CloseIfStillOpen()) {
                g_openListOptTelemetry.closedByMismatch.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
    }
    if (!skippedNativeReset) {
        pc_compat::ScarlettCommandAllocator::CloseDeferredOpenLists(allocator);
        hr = self->desktop->Reset(targetNativeAllocator, nullptr);
    }
    if (FAILED(hr)) {
        return hr;
    }
    const uint32_t dirty = side ? side->dirtyFlags : 0u;
    if (side) {
        if (side->activeQueryResolved && side->activeQueryPool && side->activeQuerySlot != UINT32_MAX) {
            const CmdListGpuActivePool* pool = side->activeQueryPool;
            if (pool->mappedReadback && !pool->failed && pool->frequencyHz > 0ull) {
                const SIZE_T byteOffset = static_cast<SIZE_T>(side->activeQuerySlot) * 2u * sizeof(UINT64);
                UINT64 ticks[2]{0ull, 0ull};
                std::memcpy(ticks, pool->mappedReadback + byteOffset, sizeof(ticks));
                if (ticks[0] > 0ull && ticks[1] >= ticks[0]) {
                    const UINT64 delta = ticks[1] - ticks[0];
                    if (delta < pool->frequencyHz * 10ull) {
                        pc_compat::GetScarlettGpuTimestampProfile().RecordSubmitActiveGpuTicks(
                            pool->frequencyHz, delta, true);
                    }
                }
            }
            side->activeQueryResolved = false;
            side->activeQuerySlot = UINT32_MAX;
        }
        ClearPendingBarriersDiscard(side);
        side->placedBufferReadbacks.clear();
        side->retainedQueryHeaps.clear();
        ClearVectorCapped(side->retainedClearLeases, 256u);
        ClearVectorCapped(side->recordedValueWaits, 64u);
        ClearVectorCapped(side->recordedValueWrites, 64u);
        side->dirtyFlags = 0u;
        side->ClearPerResetCaches();
        side->ClearFirstFailure();
    }

    self->closed = false;
    self->recordingStatus = S_OK;
    ++self->recordingGeneration;
    ++self->indirectClampBarrierEpoch;
    self->recentOpTotal = 0u;
    if (self->execProbeFlags != 0u) {
        self->execProbeFlags = 0u;
        self->execProbeDsvClear = -1.0f;
        self->execProbeClearRtvRes = nullptr;
        self->execProbeClearDsvRes = nullptr;
    }
    if (self->lastRootSrv160Mask != 0u || self->lastRootSrv160Va != 0ull) {
        self->lastRootSrv160Va = 0;
        self->lastRootSrv160VaByParam = {};
        self->lastRootSrv160Mask = 0u;
        self->lastRootSrv160LastParam = 0u;
    }
    if (self->hasLastRootC32 || self->lastRootC32Dw0 != 0u || self->lastRootC32Dw1 != 0u) {
        self->lastRootC32Dw0 = 0u;
        self->lastRootC32Dw1 = 0u;
        self->hasLastRootC32 = false;
    }
    if (self->lastPipelineWasCompute) {
        self->lastPipelineWasCompute = false;
    }
    if ((dirty & kDirtyDrawOrIndirect) != 0u) {
        self->recordedClearDraws = 0u;
        self->recordedActiveUiDraws = 0u;
        self->recordedActiveBlitDraws = 0u;
        self->recordedGBufferDraws = 0u;
        self->activeListR15Off = 0ull;
        ClearVectorCapped(self->candidateListR15Offsets, 16384u);
        self->lastExecuteIndirectCmdSig = 0ull;
        self->lastExecuteIndirectMaxCount = 0u;
        self->lastExecuteIndirectCountBuf = 0ull;
        self->lastExecuteIndirectCountOff = 0ull;
        ClearVectorCapped(self->recordedComputeCullOffsets, 16384u);
        if (!self->checkedUmaTexturesSet.empty()) {
            self->checkedUmaTexturesSet.clear();
        }
        ClearVectorCapped(self->checkedUmaTexturesThisList, 32768u);
    }
    if (self->allocator.Get() != allocator) {
        self->allocator = allocator;
    }
    if ((dirty & kDirtyTimestamps) != 0u) {
        self->timestamps.Reset();
    }
    if ((dirty & kDirtyFrameWrites) != 0u) {
        ClearVectorCapped(self->frameMarkerUploads, 8192u);
        ClearVectorCapped(self->deferredCompletionWrites, 8192u);
    }
    if ((dirty & kDirtyScratchArena) != 0u && !self->scratchArenaBlocks.empty()) {
        for (auto& blk : self->scratchArenaBlocks) {
            blk.cursor = 0;
        }
    }
    if ((dirty & kDirtyTransfers) != 0u) {
        ClearVectorCapped(self->transferResources, 32768u);
    }
    if ((dirty & kDirtyIa) != 0u) {
        ClearVectorCapped(self->indexBufferUploads, 8192u);
        ClearVectorCapped(self->stagedIndexSlices, 8192u);
        self->indexUploadCursor = 0;
        self->indexUploadCapacity = 0;
        const bool vbStagingUsed =
            !self->vertexBufferStaging.uploads.empty() ||
            !self->vertexBufferStaging.regions.empty() ||
            !self->vertexBufferStaging.activeMappedChunks.empty() ||
            self->vertexBufferStaging.pendingVbValidMask != 0u ||
            self->vertexBufferStaging.pendingVbDirtyMask != 0u ||
            self->vertexBufferStaging.hasPendingIb ||
            self->vertexBufferStaging.pendingIbDirty ||
            self->vertexBufferStaging.pendingIbUnbindRequested;
        if (vbStagingUsed) {
            self->vertexBufferStaging.Reset();
        }
        if (self->lastStagedVbVa != 0ull || vbStagingUsed) {
            self->lastStagedVbVa = 0;
            self->lastStagedVbBytes = 0;
            self->lastStagedVbStride = 0;
            self->lastNativeVbView = {};
            self->lastStagedVbViews = {};
        }
        if (self->lastStagedIbVa != 0ull) {
            self->lastStagedIbVa = 0;
            self->lastStagedIbBytes = 0;
            self->lastNativeIbView = {};
        }
    }
    if ((dirty & kDirtyDescHeaps) != 0u) {
        ClearVectorCapped(self->boundDescriptorHeaps, 1024u);
    }
    if ((dirty & (kDirtyClearRes | kDirtyClearAttach | kDirtyDrawOrIndirect)) != 0u) {
        ClearVectorCapped(self->clearResources, 4096u);
    }
    if ((dirty & kDirtyGraphicsRec) != 0u ||
        self->graphicsRecording.Active() != nullptr ||
        self->graphicsPipelineIdentity != nullptr ||
        self->lastBoundTitleRoot != nullptr) {
        self->graphicsRecording.Reset();
        self->graphicsPipelineIdentity = nullptr;
        self->lastBoundTitleRoot = nullptr;
    }
    if ((dirty & kDirtyCompute) != 0u ||
        ((dirty & kDirtyGraphicsRec) != 0u &&
         (self->computeRecording.ActiveTitlePso() != nullptr ||
          self->computeRecording.ActiveTitleRoot() != nullptr))) {
        self->computeRecording.Reset();
    }
    if ((dirty & kDirtyGraphicsRootC32) != 0u) {
        self->stagedGraphicsRootConstants.Reset();
    }
    self->ResetTranslatedGraphicsArguments();
    self->slotMemoryDirectoryState = D3D12_RESOURCE_STATE_COMMON;
    self->slotMemoryFaultState = D3D12_RESOURCE_STATE_COMMON;
    self->slotMemoryUsedInList = false;
    self->activeDesktopGraphicsRoot = nullptr;
    self->desktopGraphicsRootClobbered = false;
    if ((dirty & kDirtyDescHeaps) != 0u || self->activeDesktopDescriptorHeapCount != 0u) {
        self->activeDesktopDescriptorHeaps = {};
        self->activeDesktopDescriptorHeapCount = 0;
    }
    if ((dirty & kDirtyClearAttach) != 0u ||
        self->clearAttachments.count != 0u ||
        self->clearAttachments.depth.resource != nullptr) {
        ResetBoundAttachmentsInPlace(self->clearAttachments);
    }
    if (self->topology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED) {
        self->topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    }
    if ((self->lastRootTableArg[0] | self->lastRootTableArg[1] |
         self->lastRootTableArg[2] | self->lastRootTableArg[3]) != 0ull) {
        self->lastRootTableArg = {};
    }
    if (self->hasLastViewport || self->lastViewportCount != 0u) {
        self->lastViewport = {};
        self->hasLastViewport = false;
        self->lastViewportCount = 0u;
    }
    if (self->hasLastScissor || self->lastScissorCount != 0u) {
        self->lastScissor = {};
        self->hasLastScissor = false;
        self->lastScissorCount = 0u;
    }
    if (self->hasLastDepthBounds) {
        self->hasLastDepthBounds = false;
        self->lastDepthBoundsMin = 0.0f;
        self->lastDepthBoundsMax = 1.0f;
    }
    self->lastStencilRef = 0u;
    if (self->hasLastBlendFactor) {
        self->hasLastBlendFactor = false;
        self->lastBlendFactor = {1.0f, 1.0f, 1.0f, 1.0f};
    }
    if (!self->stream.Reset({})) {
        return E_UNEXPECTED;
    }
    if (!g_cmdListGpuActiveShuttingDown.load(std::memory_order_acquire)) {
        if (CommandListCoreSideState* const activeSide = GetOrCreateSideState(self)) {
            if (!activeSide->hasListType) {
                activeSide->listType = self->desktop->GetType();
                activeSide->hasListType = true;
            }
            if (activeSide->listType == D3D12_COMMAND_LIST_TYPE_DIRECT ||
                activeSide->listType == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
                if (!activeSide->activeQueryInitialized) {
                    activeSide->cachedActiveQueryPool = GetOrCreateCmdListGpuActivePool(self);
                    activeSide->activeQueryInitialized = true;
                }
                CmdListGpuActivePool* const pool = activeSide->cachedActiveQueryPool;
                if (pool && !pool->failed && pool->queryHeap) {
                    const UINT slot = pool->AllocateSlot();
                    self->desktop->EndQuery(pool->queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2u);
                    activeSide->activeQueryPool = pool;
                    activeSide->activeQuerySlot = slot;
                    activeSide->activeQueryResolved = false;
                }
            }
        }
    }
    if (initialState != nullptr) {
        MarkListDirty(self, kDirtyGraphicsRec | kDirtyCompute);
        ScarlettCommandList::SetGraphicsPipelineX(self, initialState);
        if (FAILED(self->recordingStatus)) {
            return self->recordingStatus;
        }
    }
    if (ShouldEmitHotDebugTrace() && IsTraceListIdentityEnabledFast()) {
        self->TraceIdentity("reset");
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE VTableResetX(
    ScarlettCommandList* self,
    ID3D12CommandAllocator* allocator,
    ID3D12PipelineState* initialState,
    UINT flags)
{
    return ResetCommandListWithInitialState(self, allocator, initialState, flags);
}

} // namespace

HRESULT STDMETHODCALLTYPE ScarlettCommandList::ResetX(ScarlettCommandList* self, ID3D12CommandAllocator* allocator,
                                                      UINT flags, UINT options)
{
    return ResetCommandListWithInitialState(
        self, allocator, reinterpret_cast<ID3D12PipelineState*>(static_cast<uintptr_t>(flags)), options);
}

void STDMETHODCALLTYPE ScarlettCommandList::SetDescriptorHeapsX(ScarlettCommandList* self, UINT count,
                                                                void* const* heaps)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    ID3D12DescriptorHeap* native[2]{};
    UINT nativeCount = 0;
    if (count > std::size(native) || (count && !heaps)) {
        self->RecordFailure("SetDescriptorHeapsX", 0x100, _ReturnAddress(), E_INVALIDARG, count, TraceArgValue(heaps));
        return;
    }
    for (UINT i = 0; i < count; ++i) {
        if (!heaps[i] || *static_cast<const void* const*>(heaps[i]) != GetScarlettDescriptorHeapVTable()) {
            self->RecordFailure("SetDescriptorHeapsX", 0x100, _ReturnAddress(), E_NOINTERFACE, count, i, TraceArgValue(heaps[i]));
            return;
        }
        auto* heap = static_cast<ScarlettDescriptorHeap*>(heaps[i])->Visible();
        if (heap) {
            native[nativeCount++] = heap;
        } else if (!ScarlettGraphicsMockEnabled()) {
            self->RecordFailure("SetDescriptorHeapsX", 0x100, _ReturnAddress(), E_INVALIDARG, count, i, TraceArgValue(heaps[i]));
            return;
        }
    }
    const HRESULT hr = pc_compat::scarlett_recording::BindDescriptorHeaps(self->desktop.Get(), {native, nativeCount});
    if (FAILED(hr)) {
        self->RecordFailure("SetDescriptorHeapsX", 0x100, _ReturnAddress(), hr, count, nativeCount);
        return;
    }
    const auto previousHeaps = std::span(self->activeDesktopDescriptorHeaps.data(),
                                         self->activeDesktopDescriptorHeapCount);
    if (nativeCount != previousHeaps.size() ||
        !std::is_permutation(previousHeaps.begin(), previousHeaps.end(), native, native + nativeCount)) {
        self->translatedGraphicsTables = {};
    }
    self->activeDesktopDescriptorHeapCount = nativeCount;
    self->activeDesktopDescriptorHeaps = {};
    for (UINT i = 0; i < nativeCount; ++i) {
        self->activeDesktopDescriptorHeaps[i] = native[i];
    }
    MarkListDirty(self, kDirtyDescHeaps);
    try {
        for (auto* heap : std::span(native, nativeCount)) {
            const auto same = [heap](const auto& retained) { return retained.Get() == heap; };
            if (std::none_of(self->boundDescriptorHeaps.begin(), self->boundDescriptorHeaps.end(), same)) {
                self->boundDescriptorHeaps.emplace_back(heap);
            }
        }
    } catch (const std::bad_alloc&) {
        self->RecordFailure("SetDescriptorHeapsX", 0x100, _ReturnAddress(), E_OUTOFMEMORY, count, nativeCount);
    }
}

HRESULT ScarlettCommandList::PrepareFrameWrites(UINT_PTR address)
{
    if (!address || !poolView || closed) {
        return DXGI_ERROR_INVALID_CALL;
    }
    if (hasFrameWrites) {
        return S_OK;
    }
    MEMORY_BASIC_INFORMATION region{};
    if (!VirtualQuery(reinterpret_cast<void*>(address), &region, sizeof(region))) {
        return E_INVALIDARG;
    }
    ComPtr<ID3D12Device> device;
    ID3D12Device* devPtr = cachedDesktopDevice.Get();
    if (!devPtr) {
        const HRESULT hr = desktop->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
        devPtr = device.Get();
    }
    const HRESULT opened = frameWrites.Open(devPtr, region.AllocationBase);
    hasFrameWrites = SUCCEEDED(opened);
    return opened;
}

void STDMETHODCALLTYPE ScarlettCommandList::WriteFrameMarkerX(ScarlettCommandList* self, UINT_PTR address, UINT32 value,
                                                              UINT mode, UINT flags)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled() && flags == 0u) {
        if (!self->poolView || self->closed) {
            self->RecordFailure("WriteFrameMarkerX", 0x238, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                                address, value, mode);
            return;
        }
        const UINT64 resolved = pc_compat::TranslateScarlettUmaAlias(static_cast<UINT64>(address));
        const UINT64 alignedQword = resolved & ~7ull;
        bool skipNative = false;
        bool writableKnown = false;
        bool isWritable = false;
        if (self->hasFrameWrites) {
            skipNative = self->frameWrites.IsCpuFallback();
        } else {
            SIZE_T regionSize = 0u;
            bool isXmemUma = false;
            writableKnown = true;
            isWritable = (resolved != 0ull && (resolved % sizeof(UINT32)) == 0ull) &&
                         FastQueryWritableCompletionQword(alignedQword, &regionSize, &isXmemUma);
            if (!isWritable || isXmemUma || regionSize > static_cast<SIZE_T>(4u) * 1024u * 1024u) {
                skipNative = true;
            }
        }
        HRESULT hr = skipNative ? DXGI_ERROR_UNSUPPORTED : self->PrepareFrameWrites(address);
        bool needsDeferredPublish = false;
        if (SUCCEEDED(hr)) {
            if (self->frameWrites.IsCpuFallback()) {
                hr = DXGI_ERROR_UNSUPPORTED;
            } else {
                FlushPendingBarriersIfAny(self);
                hr = self->frameWrites.RecordWrite(self->desktop.Get(), address, value);
                if (SUCCEEDED(hr)) {
                    MarkListDirty(self, kDirtyFrameWrites);
                }
            }
        }
        if (FAILED(hr)) {
            const bool writable = writableKnown
                ? isWritable
                : (resolved != 0ull && (resolved % sizeof(UINT32)) == 0ull &&
                   IsWritableCompletionQword(alignedQword));
            if (writable) {
                needsDeferredPublish = true;
                MarkListDirty(self, kDirtyFrameWrites);
                hr = S_OK;
            } else {
                hr = E_INVALIDARG;
            }
        }
        if (SUCCEEDED(hr) && resolved != 0ull) {
            if (CommandListCoreSideState* const side = GetOrCreateSideState(self)) {
                try {
                    side->recordedValueWrites.push_back(
                        ScarlettRecordedValueWrite{resolved, static_cast<UINT64>(value), false, needsDeferredPublish});
                } catch (const std::bad_alloc&) {
                    hr = E_OUTOFMEMORY;
                }
            }
        }
        if (FAILED(hr)) {
            self->RecordFailure("WriteFrameMarkerX", 0x238, _ReturnAddress(), hr, address, value, mode);
        }
        GetTelemetryCollector().IncFrameMarkers();
        return;
    }
    HRESULT hr = mode || flags ? DXGI_ERROR_UNSUPPORTED : self->PrepareFrameWrites(address);
    if (SUCCEEDED(hr)) {
        if (!self->frameWrites.IsCpuFallback()) {
            FlushPendingBarriersIfAny(self);
        }
        hr = self->frameWrites.RecordWrite(self->desktop.Get(), address, value);
    }
    if (FAILED(hr)) {
        self->RecordFailure("WriteFrameMarkerX", 0x238, _ReturnAddress(), hr, address, value, mode);
    }
    GetTelemetryCollector().IncFrameMarkers();
    static std::atomic<uint64_t> s_frameMarkerTrace{0};
    if (ShouldEmitHotDebugTrace() && pc_compat::ShouldSampleHotTrace(s_frameMarkerTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett frame marker value=%u -> 0x%08lX", value, static_cast<DWORD>(hr));
    }
}

namespace {

HRESULT RecordFrameValue64(ScarlettCommandList* self, UINT_PTR address, UINT64 value,
                           bool& usedDeferredCpuFallback)
{
    const bool mockEnabled = ScarlettGraphicsMockEnabled();
    bool skipNativeFrameWrites = false;
    UINT64 resolvedMockAddr = 0ull;
    bool resolvedWritableKnown = false;
    bool resolvedIsWritable = false;
    if (mockEnabled) {
        resolvedMockAddr = pc_compat::TranslateScarlettUmaAlias(static_cast<UINT64>(address));
        if (self->hasFrameWrites) {
            skipNativeFrameWrites = self->frameWrites.IsCpuFallback();
        } else {
            SIZE_T regionSize = 0u;
            bool isXmemUma = false;
            resolvedWritableKnown = true;
            resolvedIsWritable = FastQueryWritableCompletionQword(resolvedMockAddr, &regionSize, &isXmemUma);
            if (!resolvedIsWritable || isXmemUma || regionSize > static_cast<SIZE_T>(4u) * 1024u * 1024u) {
                skipNativeFrameWrites = true;
            }
        }
    }
    HRESULT hr = skipNativeFrameWrites ? DXGI_ERROR_UNSUPPORTED : self->PrepareFrameWrites(address);
    if (SUCCEEDED(hr)) {
        if (mockEnabled && self->frameWrites.IsCpuFallback()) {
            hr = DXGI_ERROR_UNSUPPORTED;
        } else {
            FlushPendingBarriersIfAny(self);
            hr = self->frameWrites.RecordWrite64(self->desktop.Get(), address, value, self->frameMarkerUploads);
            if (SUCCEEDED(hr) && !self->frameMarkerUploads.empty()) {
                MarkListDirty(self, kDirtyFrameWrites);
            }
        }
    }
    if (FAILED(hr) && mockEnabled) {
        const UINT64 resolved = resolvedMockAddr
            ? resolvedMockAddr
            : pc_compat::TranslateScarlettUmaAlias(static_cast<UINT64>(address));
        const bool writable = resolvedWritableKnown ? resolvedIsWritable : IsWritableCompletionQword(resolved);
        if (writable) {
            try {
                self->deferredCompletionWrites.emplace_back(resolved, value);
                MarkListDirty(self, kDirtyFrameWrites);
                usedDeferredCpuFallback = true;
                hr = S_OK;
            } catch (const std::bad_alloc&) {
                hr = E_OUTOFMEMORY;
            }
        } else {
            hr = E_INVALIDARG;
        }
    }
    return hr;
}

} // namespace

void STDMETHODCALLTYPE ScarlettCommandList::WriteCompletionX(ScarlettCommandList* self, UINT_PTR address, UINT event,
                                                             UINT64 value, UINT mode)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (!self->poolView || self->closed) {
        self->RecordFailure("WriteCompletionX", 0x250, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            address, event, mode);
        return;
    }
    if (TranslatedOnlyModeEnabled()) {
        // Slot 0x250 on Scarlett is Wait64BitValueFromMemory(address, comparison, refValue, flags).
        // Never overwrite memory here; record the wait for cross-queue GPU ordering at submission time.
        const UINT64 resolved = pc_compat::TranslateScarlettUmaAlias(static_cast<UINT64>(address));
        if (resolved != 0ull) {
            if (CommandListCoreSideState* const side = GetOrCreateSideState(self)) {
                try {
                    side->recordedValueWaits.push_back(
                        ScarlettRecordedValueWait{resolved, value, ~0ull, event, true});
                } catch (const std::bad_alloc&) {
                    self->RecordFailure("WaitValue64X", 0x250, _ReturnAddress(), E_OUTOFMEMORY,
                                        address, event, mode);
                    return;
                }
            }
        }
        GetTelemetryCollector().IncCompletions();
        static std::atomic<uint64_t> s_wait64Trace{0};
        if (ShouldEmitHotDebugTrace() && pc_compat::ShouldSampleHotTrace(s_wait64Trace, false)) {
            pc_compat::Trace("[pc_compat] Scarlett WaitValue64X cmp=%u flags=%u addr=0x%llX resolved=0x%llX ref=%llu",
                             event, mode, static_cast<unsigned long long>(address),
                             static_cast<unsigned long long>(resolved),
                             static_cast<unsigned long long>(value));
        }
        return;
    }
    const auto type = GetCachedListType(self);
    const bool supported = event == 7 &&
        (type == D3D12_COMMAND_LIST_TYPE_DIRECT || type == D3D12_COMMAND_LIST_TYPE_COMPUTE) &&
        (mode == 0 || mode == 1);
    bool usedDeferredCpuFallback = false;
    const HRESULT hr = supported
        ? RecordFrameValue64(self, address, value, usedDeferredCpuFallback)
        : DXGI_ERROR_UNSUPPORTED;
    if (FAILED(hr)) {
        self->RecordFailure("WriteCompletionX", 0x250, _ReturnAddress(), hr, address, event, mode);
    }
    GetTelemetryCollector().IncCompletions();
    static std::atomic<uint64_t> s_compMarkerTrace{0};
    if (ShouldEmitHotDebugTrace() && pc_compat::ShouldSampleHotTrace(s_compMarkerTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett completion marker event=%u mode=%u addr=0x%llX value=%llu "
                         "fallback=%u -> 0x%08lX",
                         event, mode, static_cast<unsigned long long>(address), value,
                         usedDeferredCpuFallback ? 1u : 0u, static_cast<DWORD>(hr));
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::WriteTimestampX(ScarlettCommandList* self, UINT_PTR address,
                                                            UINT64 word1, UINT64 word2, UINT selector)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (selector == 0u && TranslatedOnlyModeEnabled()) {
        const auto type = GetCachedListType(self);
        bool deferred = false;
        HRESULT hr = DXGI_ERROR_INVALID_CALL;
        if (!self->closed && (type == D3D12_COMMAND_LIST_TYPE_DIRECT ||
                              type == D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
            hr = RecordFrameValue64(self, address, word1, deferred);
            if (SUCCEEDED(hr)) {
                const UINT64 resolved = pc_compat::TranslateScarlettUmaAlias(static_cast<UINT64>(address));
                if (resolved != 0ull) {
                    if (CommandListCoreSideState* const side = GetOrCreateSideState(self)) {
                        try {
                            side->recordedValueWrites.push_back(
                                ScarlettRecordedValueWrite{resolved, word1, true, false});
                        } catch (const std::bad_alloc&) {
                            hr = E_OUTOFMEMORY;
                        }
                    }
                }
            }
        }
        if (FAILED(hr)) {
            self->RecordFailure("WriteFrameValue64X", 0x240, _ReturnAddress(), hr, address, word2);
        }
        GetTelemetryCollector().IncFrameMarkers();
        return;
    }
    PrepareWorkAndMarkDirty(self, kDirtyTimestamps);
    const HRESULT hr = self->closed ? DXGI_ERROR_INVALID_CALL
        : self->timestamps.Record(self->desktop.Get(), address, word1, word2, selector, 0u,
                                  ScarlettGraphicsMockEnabled());
    if (FAILED(hr)) {
        self->RecordFailure("WriteTimestampX", 0x240, _ReturnAddress(), hr, address, selector);
    }
    GetTelemetryCollector().IncTimestamps();
    static std::atomic<uint64_t> s_tsRecTrace{0};
    if (ShouldEmitHotDebugTrace() && pc_compat::ShouldSampleHotTrace(s_tsRecTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett timestamp recording selector=%u -> 0x%08lX",
                         selector, static_cast<DWORD>(hr));
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::ClearRenderTargetX(ScarlettCommandList* self, SIZE_T target, const float* color,
                                                               UINT rectCount, const D3D12_RECT* rects)
{
    if (!self) {
        return;
    }
    if (self->desktop && !self->closed) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    self->RecordStartupClear(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 0x1A0, _ReturnAddress(), target, "clear RTV",
        [&](const pc_compat::ScarlettClearView& view) -> HRESULT {
            std::array<float, 4> values{};
            if (!color ||
                !FastSehCopyCurrentProcessMemory(values.data(), color, sizeof(values))) {
                return E_INVALIDARG;
            }
            constexpr UINT kMaxClearRects = 4096u;
            constexpr UINT kStackClearRects = 64u;
            std::array<D3D12_RECT, kStackClearRects> stackRects{};
            std::vector<D3D12_RECT> heapRects;
            D3D12_RECT* rectPtr = nullptr;
            if (rectCount > 0u) {
                if (!rects || rectCount > kMaxClearRects) {
                    return E_INVALIDARG;
                }
                if (rectCount <= kStackClearRects) {
                    rectPtr = stackRects.data();
                } else {
                    try {
                        heapRects.resize(rectCount);
                    } catch (const std::bad_alloc&) {
                        return E_OUTOFMEMORY;
                    }
                    rectPtr = heapRects.data();
                }
                if (!FastSehCopyCurrentProcessMemory(
                        rectPtr, rects, static_cast<SIZE_T>(rectCount) * sizeof(D3D12_RECT))) {
                    return E_INVALIDARG;
                }
                for (UINT i = 0u; i < rectCount; ++i) {
                    if (rectPtr[i].left > rectPtr[i].right || rectPtr[i].top > rectPtr[i].bottom) {
                        return E_INVALIDARG;
                    }
                }
            }
            CommandListCoreSideState* const side = GetOrCreateSideState(self);
            D3D12_RESOURCE_DESC rtDesc{};
            HRESULT hr = ValidateClearViewFast(self, side, view, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, rtDesc);
            if (FAILED(hr)) {
                return hr;
            }
            if (!pc_compat::scarlett_clear_detail::IsCompatibleRtvClearFormat(rtDesc.Format, view.format)) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            hr = RetainClearResourceFast(self->clearResources, side, view.resource.Get());
            if (FAILED(hr)) {
                return hr;
            }
            GetTelemetryCollector().IncClearRtvs();
            const bool emitTrace = ShouldEmitHotDebugTrace();
            if (emitTrace) {
                static std::atomic<uint32_t> s_clearDiagCount{0u};
                static std::mutex clearDiagMutex;
                static std::unordered_set<ID3D12Resource*> loggedClearRts;
                bool doLog = false;
                if (s_clearDiagCount.load(std::memory_order_relaxed) < 16u) {
                    std::lock_guard<std::mutex> lock(clearDiagMutex);
                    if (loggedClearRts.size() < 16u && loggedClearRts.insert(view.resource.Get()).second) {
                        s_clearDiagCount.store(static_cast<uint32_t>(loggedClearRts.size()), std::memory_order_relaxed);
                        doLog = true;
                    }
                }
                if (doLog && view.resource) {
                    pc_compat::Trace("[pc_compat][clear_rtv] res=%p(%llux%u,f=%u) rgba=(%.3f,%.3f,%.3f,%.3f)",
                                     view.resource.Get(), static_cast<unsigned long long>(rtDesc.Width), rtDesc.Height,
                                     static_cast<UINT>(rtDesc.Format), values[0], values[1], values[2], values[3]);
                }
            }
            if (view.resource && self->activePassShared) {
                static std::atomic<uint64_t> s_sceneClearDiag{0};
                if (rtDesc.Width >= 1920u) {
                    self->execProbeFlags |= (1u << 0u);
                    self->execProbeClearRtvRes = view.resource.Get();
                }
                if (emitTrace && s_sceneClearDiag.load(std::memory_order_relaxed) < 8u) {
                    auto hdrRt = self->activePassShared->SnapshotHdrSceneTarget();
                    ComPtr<ID3D12Resource> gb0, gb1, gb2, gbDsv;
                    DXGI_FORMAT f0 = DXGI_FORMAT_UNKNOWN, f1 = DXGI_FORMAT_UNKNOWN, f2 = DXGI_FORMAT_UNKNOWN, fd = DXGI_FORMAT_UNKNOWN;
                    self->activePassShared->SnapshotGBufferTargets(gb0, f0, gb1, f1, gb2, f2, gbDsv, fd);
                    if (view.resource.Get() == hdrRt.Get() || view.resource.Get() == gb0.Get()) {
                        const uint64_t cn = s_sceneClearDiag.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        if (cn <= 8u) {
                            pc_compat::Trace("[pc_compat][scene3d] ClearSceneRtv #%llu res=%p(%s) rgba=(%.3f,%.3f,%.3f,%.3f)",
                                             static_cast<unsigned long long>(cn), view.resource.Get(),
                                             view.resource.Get() == hdrRt.Get() ? "HDR" : "GB0",
                                             values[0], values[1], values[2], values[3]);
                        }
                    }
                }
            }
            const bool canTransition = !IsUploadOrReadbackHeapResource(view.resource.Get(), side);
            if (canTransition) {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition = {
                    view.resource.Get(),
                    D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_COMMON,
                    D3D12_RESOURCE_STATE_RENDER_TARGET
                };
                if (side) {
                    EnqueueNativeBarrier(self, *side, barrier);
                    FlushPendingBarriersLocked(self, *side);
                    self->desktop->ClearRenderTargetView(view.handle, values.data(), rectCount, rectPtr);
                    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                    EnqueueNativeBarrier(self, *side, barrier);
                } else {
                    self->desktop->ResourceBarrier(1u, &barrier);
                    self->desktop->ClearRenderTargetView(view.handle, values.data(), rectCount, rectPtr);
                    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                    self->desktop->ResourceBarrier(1u, &barrier);
                }
            } else {
                if (side) {
                    FlushPendingBarriersLocked(self, *side);
                }
                self->desktop->ClearRenderTargetView(view.handle, values.data(), rectCount, rectPtr);
            }
            return S_OK;
        });
}

void STDMETHODCALLTYPE ScarlettCommandList::ClearDepthStencilX(ScarlettCommandList* self, SIZE_T target, D3D12_CLEAR_FLAGS flags,
                                                               float depth, UINT8 stencil, UINT rectCount, const D3D12_RECT* rects)
{
    if (!self) {
        return;
    }
    if (self->desktop && !self->closed) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    self->RecordStartupClear(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 0x198, _ReturnAddress(), target, "clear DSV",
        [&](const pc_compat::ScarlettClearView& view) -> HRESULT {
            constexpr UINT kMaxClearRects = 4096u;
            constexpr UINT kStackClearRects = 64u;
            std::array<D3D12_RECT, kStackClearRects> stackRects{};
            std::vector<D3D12_RECT> heapRects;
            D3D12_RECT* rectPtr = nullptr;
            if (rectCount > 0u) {
                if (!rects || rectCount > kMaxClearRects) {
                    return E_INVALIDARG;
                }
                if (rectCount <= kStackClearRects) {
                    rectPtr = stackRects.data();
                } else {
                    try {
                        heapRects.resize(rectCount);
                    } catch (const std::bad_alloc&) {
                        return E_OUTOFMEMORY;
                    }
                    rectPtr = heapRects.data();
                }
                if (!FastSehCopyCurrentProcessMemory(
                        rectPtr, rects, static_cast<SIZE_T>(rectCount) * sizeof(D3D12_RECT))) {
                    return E_INVALIDARG;
                }
                for (UINT i = 0u; i < rectCount; ++i) {
                    if (rectPtr[i].left > rectPtr[i].right || rectPtr[i].top > rectPtr[i].bottom) {
                        return E_INVALIDARG;
                    }
                }
            }
            CommandListCoreSideState* const side = GetOrCreateSideState(self);
            D3D12_RESOURCE_DESC d{};
            HRESULT hr = ValidateClearViewFast(self, side, view, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, d);
            if (FAILED(hr)) {
                return hr;
            }
            const auto typeless = pc_compat::scarlett_clear_detail::TypelessDepthFormat(view.format);
            if (typeless == DXGI_FORMAT_UNKNOWN || (view.format != d.Format && typeless != d.Format)) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            constexpr UINT allowedClear = D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL;
            constexpr UINT allowedView = D3D12_DSV_FLAG_READ_ONLY_DEPTH | D3D12_DSV_FLAG_READ_ONLY_STENCIL;
            const bool hasStencil = view.format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                                    view.format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
            D3D12_CLEAR_FLAGS effectiveFlags = flags;
            if (ScarlettGraphicsMockEnabled()) {
                UINT masked = static_cast<UINT>(flags) & allowedClear;
                if ((view.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) != 0) {
                    masked &= ~static_cast<UINT>(D3D12_CLEAR_FLAG_DEPTH);
                }
                if (!hasStencil || (view.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_STENCIL) != 0) {
                    masked &= ~static_cast<UINT>(D3D12_CLEAR_FLAG_STENCIL);
                }
                effectiveFlags = static_cast<D3D12_CLEAR_FLAGS>(masked);
                if (effectiveFlags == 0) {
                    return S_OK;
                }
                if ((effectiveFlags & D3D12_CLEAR_FLAG_DEPTH) != 0 &&
                    (!std::isfinite(depth) || depth < 0.0f || depth > 1.0f)) {
                    return E_INVALIDARG;
                }
            } else {
                const bool reqDepth = (flags & D3D12_CLEAR_FLAG_DEPTH) != 0;
                const bool reqStencil = (flags & D3D12_CLEAR_FLAG_STENCIL) != 0;
                if (!flags || (static_cast<UINT>(flags) & ~allowedClear) ||
                    (static_cast<UINT>(view.dsvFlags) & ~allowedView) ||
                    (reqDepth && ((view.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) ||
                                  !std::isfinite(depth) || depth < 0.0f || depth > 1.0f)) ||
                    (reqStencil && (!hasStencil || (view.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_STENCIL)))) {
                    return E_INVALIDARG;
                }
            }
            const bool clearDepth = (effectiveFlags & D3D12_CLEAR_FLAG_DEPTH) != 0;
            hr = RetainClearResourceFast(self->clearResources, side, view.resource.Get());
            if (FAILED(hr)) {
                return hr;
            }
            GetTelemetryCollector().IncClearDsvs();
            static std::atomic<uint64_t> s_dsvClearDiag{0};
            if (ShouldEmitHotDebugTrace() && d.Width >= 1920u && s_dsvClearDiag.load(std::memory_order_relaxed) < 16u) {
                const uint64_t n = s_dsvClearDiag.fetch_add(1u, std::memory_order_relaxed) + 1u;
                if (n <= 16u) {
                    pc_compat::Trace("[pc_compat][scene3d] ClearDepthStencilX #%llu dsv=%p (%llux%u fmt=%u) flags=0x%X depth=%.4f stencil=%u",
                                     static_cast<unsigned long long>(n), view.resource.Get(),
                                     static_cast<unsigned long long>(d.Width), d.Height, static_cast<UINT>(view.format),
                                     static_cast<UINT>(effectiveFlags), depth, static_cast<UINT>(stencil));
                }
            }
            if (view.resource && self->activePassShared && clearDepth) {
                self->activePassShared->RecordDsvClearDepth(view.resource.Get(), depth);
                if (d.Width >= 1920u) {
                    self->execProbeFlags |= (1u << 1u);
                    self->execProbeDsvClear = depth;
                    self->execProbeClearDsvRes = view.resource.Get();
                }
            }
            const bool canTransition = !IsUploadOrReadbackHeapResource(view.resource.Get(), side);
            if (canTransition) {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition = {
                    view.resource.Get(),
                    D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_COMMON,
                    D3D12_RESOURCE_STATE_DEPTH_WRITE
                };
                if (side) {
                    EnqueueNativeBarrier(self, *side, barrier);
                    FlushPendingBarriersLocked(self, *side);
                    self->desktop->ClearDepthStencilView(view.handle, effectiveFlags, clearDepth ? depth : 0.0f, stencil, rectCount, rectPtr);
                    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
                    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                    EnqueueNativeBarrier(self, *side, barrier);
                } else {
                    self->desktop->ResourceBarrier(1u, &barrier);
                    self->desktop->ClearDepthStencilView(view.handle, effectiveFlags, clearDepth ? depth : 0.0f, stencil, rectCount, rectPtr);
                    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
                    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                    self->desktop->ResourceBarrier(1u, &barrier);
                }
            } else {
                if (side) {
                    FlushPendingBarriersLocked(self, *side);
                }
                self->desktop->ClearDepthStencilView(view.handle, effectiveFlags, clearDepth ? depth : 0.0f, stencil, rectCount, rectPtr);
            }
            return S_OK;
        });
}

void STDMETHODCALLTYPE ScarlettCommandList::SetShadingRateX(ScarlettCommandList* self, UINT rate, const UINT* combinerArgs)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    HRESULT hr = DXGI_ERROR_UNSUPPORTED;
    std::array<UINT, 2> args{};
    const bool rateValid = rate == D3D12_SHADING_RATE_1X1 || rate == D3D12_SHADING_RATE_1X2 ||
        rate == D3D12_SHADING_RATE_2X1 || rate == D3D12_SHADING_RATE_2X2 ||
        rate == D3D12_SHADING_RATE_2X4 || rate == D3D12_SHADING_RATE_4X2 || rate == D3D12_SHADING_RATE_4X4;
    if (!self->closed && GetCachedListType(self) == D3D12_COMMAND_LIST_TYPE_DIRECT && rateValid &&
        (!combinerArgs || FastSehCopyCurrentProcessMemory(args.data(), combinerArgs, sizeof(args))) &&
        args[0] <= D3D12_SHADING_RATE_COMBINER_SUM && args[1] <= D3D12_SHADING_RATE_COMBINER_SUM) {
        if (!self->cachedFeatures.initialized) {
            ComPtr<ID3D12Device> device;
            ID3D12Device* devPtr = self->cachedDesktopDevice.Get();
            if (!devPtr) {
                hr = self->desktop->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
                if (SUCCEEDED(hr)) {
                    devPtr = device.Get();
                }
            } else {
                hr = S_OK;
            }
            if (SUCCEEDED(hr) && devPtr) {
                self->cachedFeatures = CachedDeviceFeatures::Query(devPtr);
            }
        } else {
            hr = S_OK;
        }
        const bool defaultCombiners = args[0] == D3D12_SHADING_RATE_COMBINER_PASSTHROUGH &&
                                      args[1] == D3D12_SHADING_RATE_COMBINER_PASSTHROUGH;
        if (SUCCEEDED(hr)) {
            const bool wantsSum = args[0] == D3D12_SHADING_RATE_COMBINER_SUM ||
                                  args[1] == D3D12_SHADING_RATE_COMBINER_SUM;
            const bool sumSupported = !wantsSum || self->cachedFeatures.vrsSumCombinerSupported;
            const bool tier2 = self->cachedFeatures.vrsTier >= D3D12_VARIABLE_SHADING_RATE_TIER_2;
            if (self->cachedFeatures.vrsTier == D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED) {
                hr = rate == D3D12_SHADING_RATE_1X1 && defaultCombiners ? S_OK : DXGI_ERROR_UNSUPPORTED;
            } else if ((!defaultCombiners && !tier2) || !sumSupported ||
                       (rate > D3D12_SHADING_RATE_2X2 && !self->cachedFeatures.vrsAdditionalShadingRates)) {
                hr = DXGI_ERROR_UNSUPPORTED;
            } else {
                CommandListCoreSideState* const side = GetOrCreateSideState(self);
                ID3D12GraphicsCommandList5* list5Ptr = nullptr;
                ComPtr<ID3D12GraphicsCommandList5> tempList5;
                if (side) {
                    if (!side->queriedList5) {
                        side->queriedList5 = true;
                        hr = self->desktop.As(&side->list5);
                    } else {
                        hr = side->list5 ? S_OK : E_NOINTERFACE;
                    }
                    list5Ptr = side->list5.Get();
                } else {
                    hr = self->desktop.As(&tempList5);
                    list5Ptr = tempList5.Get();
                }
                if (SUCCEEDED(hr) && list5Ptr) {
                    const D3D12_SHADING_RATE_COMBINER combiners[]{
                        static_cast<D3D12_SHADING_RATE_COMBINER>(args[0]),
                        static_cast<D3D12_SHADING_RATE_COMBINER>(args[1])};
                    list5Ptr->RSSetShadingRate(static_cast<D3D12_SHADING_RATE>(rate), tier2 ? combiners : nullptr);
                }
            }
        }
    }
    if (FAILED(hr)) {
        self->RecordFailure("SetShadingRateX", 0x3F0, _ReturnAddress(), hr, rate, args[0], args[1]);
    }
    static std::atomic<uint64_t> s_vrsTrace{0};
    if (ShouldEmitHotDebugTrace() && pc_compat::ShouldSampleHotTrace(s_vrsTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett shading rate=%u combiners=%u,%u -> 0x%08lX",
                         rate, args[0], args[1], static_cast<DWORD>(hr));
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::CopyBufferRegionX(
    ScarlettCommandList* self, ID3D12Resource* dest, UINT64 destOffset,
    ID3D12Resource* source, UINT64 sourceOffset, UINT64 bytes)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->desktop && !self->closed) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    CommandListCoreSideState* const side = FindSideState(self);
    if (!self->closed && dest && source) {
        ID3D12Resource* const dstNatSame = pc_compat::ScarlettResource::Unwrap(dest);
        ID3D12Resource* const srcNatSame = pc_compat::ScarlettResource::Unwrap(source);
        if (dstNatSame && dstNatSame == srcNatSame && destOffset == sourceOffset) {
            if (bytes > 0ull && TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled()) {
                const UINT64 markEnd = (bytes > UINT64_MAX - destOffset) ? UINT64_MAX : (destOffset + bytes);
                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNatSame, destOffset, markEnd);
            }
            return;
        }
    }
    HRESULT cpuCopyHr = S_OK;
    if (TryCopyUmaBufferFromCpuSource(self, side, dest, destOffset, source, sourceOffset, bytes, cpuCopyHr)) {
        if (FAILED(cpuCopyHr)) {
            self->RecordFailure("CopyBufferRegionX", 0x78, _ReturnAddress(), cpuCopyHr, destOffset, sourceOffset, bytes);
        }
        return;
    }
    if (!self->closed && dest && source && bytes > 0ull) {
        ID3D12Resource* const dstNat = pc_compat::ScarlettResource::Unwrap(dest);
        ID3D12Resource* const srcNat = pc_compat::ScarlettResource::Unwrap(source);
        if (dstNat && dstNat == srcNat && destOffset != sourceOffset) {
            // D3D12 forbids CopyBufferRegion with pDstBuffer == pSrcBuffer even for non-overlapping ranges.
            // Stage GPU-to-GPU self-copies through a temporary DEFAULT buffer.
            HRESULT selfHr = DXGI_ERROR_UNSUPPORTED;
            if (!IsUploadOrReadbackHeapResource(dstNat, side)) {
                ID3D12Device* dev = self->cachedDesktopDevice.Get();
                ComPtr<ID3D12Device> fetchedDev;
                if (!dev && self->desktop &&
                    SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fetchedDev.GetAddressOf())))) {
                    dev = fetchedDev.Get();
                }
                if (dev) {
                    D3D12_HEAP_PROPERTIES defHeap{};
                    defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
                    D3D12_RESOURCE_DESC tmpDesc{};
                    tmpDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    tmpDesc.Width = bytes;
                    tmpDesc.Height = 1u;
                    tmpDesc.DepthOrArraySize = 1u;
                    tmpDesc.MipLevels = 1u;
                    tmpDesc.Format = DXGI_FORMAT_UNKNOWN;
                    tmpDesc.SampleDesc.Count = 1u;
                    tmpDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    ComPtr<ID3D12Resource> tmpBuf;
                    selfHr = dev->CreateCommittedResource(
                        &defHeap, D3D12_HEAP_FLAG_NONE, &tmpDesc,
                        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(tmpBuf.GetAddressOf()));
                    if (SUCCEEDED(selfHr) && tmpBuf) {
                        if (side) {
                            FlushPendingBarriersLocked(self, *side);
                        }
                        const bool doCommonTransitions =
                            TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled();
                        const auto previous = self->computeRecording.UmaPoolStateBeforeCopy(dstNat);
                        if (doCommonTransitions && previous != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                            D3D12_RESOURCE_BARRIER toSrc{};
                            toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            toSrc.Transition = {
                                dstNat, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                previous, D3D12_RESOURCE_STATE_COPY_SOURCE};
                            self->desktop->ResourceBarrier(1u, &toSrc);
                        }
                        self->desktop->CopyBufferRegion(tmpBuf.Get(), 0ull, dstNat, sourceOffset, bytes);
                        D3D12_RESOURCE_BARRIER midBarriers[2]{};
                        UINT midCount = 0u;
                        midBarriers[midCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        midBarriers[midCount].Transition = {
                            tmpBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
                        ++midCount;
                        if (doCommonTransitions) {
                            midBarriers[midCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            midBarriers[midCount].Transition = {
                                dstNat, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
                            ++midCount;
                        }
                        self->desktop->ResourceBarrier(midCount, midBarriers);
                        self->desktop->CopyBufferRegion(dstNat, destOffset, tmpBuf.Get(), 0ull, bytes);
                        if (doCommonTransitions && previous != D3D12_RESOURCE_STATE_COPY_DEST) {
                            D3D12_RESOURCE_BARRIER toCommon{};
                            toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            toCommon.Transition = {
                                dstNat, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_COPY_DEST, previous};
                            self->desktop->ResourceBarrier(1u, &toCommon);
                        }
                        RetainTransferResourceDedup(self->transferResources, dstNat);
                        RetainTransferResourceDedup(self->transferResources, tmpBuf.Get());
                        if (doCommonTransitions) {
                            const UINT64 markEnd = (bytes > UINT64_MAX - destOffset) ? UINT64_MAX : (destOffset + bytes);
                            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNat, destOffset, markEnd);
                            TryQueueBufferCpuReadback(self, side, dest, dstNat, destOffset, bytes);
                            g_umaCopySyncTelemetry.bufGpuSrc.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        self->NotifyIndirectClampBarrierOrWrite(dstNat);
                    }
                }
            }
            if (FAILED(selfHr)) {
                self->RecordFailure("CopyBufferRegionX", 0x78, _ReturnAddress(), selfHr, destOffset, sourceOffset, bytes);
            }
            return;
        }
    }
    CommonCopyBarrierContext barrierCtx{};
    const bool useCommonCopyBarriers =
        !self->closed && dest && source && bytes > 0ull && dest != source &&
        TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled();
    ID3D12Resource* dstNativeForMark = nullptr;
    if (useCommonCopyBarriers) {
        ID3D12Resource* const dstNative = pc_compat::ScarlettResource::Unwrap(dest);
        ID3D12Resource* const srcNative = pc_compat::ScarlettResource::Unwrap(source);
        dstNativeForMark = dstNative;
        if (dstNative && srcNative && dstNative != srcNative) {
            barrierCtx.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                     D3D12_RESOURCE_STATE_COPY_DEST, side,
                                     self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
            barrierCtx.AddTransition(srcNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                     D3D12_RESOURCE_STATE_COPY_SOURCE, side,
                                     self->computeRecording.UmaPoolStateBeforeCopy(srcNative));
        }
    }
    const HRESULT hr = !self->closed
        ? pc_compat::native_transfer::Recorder(*self->desktop.Get(), self->transferResources,
                                               barrierCtx.count > 0u ? &CommonCopyBarrierContext::PreSync : nullptr,
                                               barrierCtx.count > 0u ? &barrierCtx : nullptr, self->cachedDesktopDevice.Get())
              .CopyBufferRegion(dest, destOffset, source, sourceOffset, bytes)
        : DXGI_ERROR_INVALID_CALL;
    barrierCtx.Restore(self->desktop.Get());
    if (SUCCEEDED(hr)) {
        if (dstNativeForMark) {
            self->NotifyIndirectClampBarrierOrWrite(dstNativeForMark);
        } else if (dest) {
            self->NotifyIndirectClampBarrierOrWrite(pc_compat::ScarlettResource::Unwrap(dest));
        }
        if (useCommonCopyBarriers && dstNativeForMark && bytes > 0ull) {
            const UINT64 markEnd = (bytes > UINT64_MAX - destOffset) ? UINT64_MAX : (destOffset + bytes);
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNativeForMark, destOffset, markEnd);
            TryQueueBufferCpuReadback(self, side, dest, dstNativeForMark, destOffset, bytes);
            g_umaCopySyncTelemetry.bufGpuSrc.fetch_add(1ull, std::memory_order_relaxed);
        }
    } else {
        self->RecordFailure("CopyBufferRegionX", 0x78, _ReturnAddress(), hr, destOffset, sourceOffset, bytes);
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::CopyTextureRegionX(
    ScarlettCommandList* self, const D3D12_TEXTURE_COPY_LOCATION* dest, UINT dstX, UINT dstY, UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION* source, const D3D12_BOX* sourceBox)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->desktop && !self->closed) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    CommandListCoreSideState* const side = FindSideState(self);
    if (!self->closed && dest && source) {
        ID3D12Resource* const dstNatCheck = pc_compat::ScarlettResource::Unwrap(dest->pResource);
        ID3D12Resource* const srcNatCheck = pc_compat::ScarlettResource::Unwrap(source->pResource);
        if (dstNatCheck && srcNatCheck && dstNatCheck == srcNatCheck &&
            (dest->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
             source->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
             dest->SubresourceIndex == source->SubresourceIndex)) {
            if (TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled()) {
                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNatCheck, 0ull, UINT64_MAX);
            }
            return;
        }
        if (dstNatCheck && srcNatCheck) {
            const DXGI_FORMAT dstFmt = (dest->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
                ? dest->PlacedFootprint.Footprint.Format
                : dstNatCheck->GetDesc().Format;
            const DXGI_FORMAT srcFmt = (source->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
                ? source->PlacedFootprint.Footprint.Format
                : srcNatCheck->GetDesc().Format;
            if (!pc_compat::native_transfer::detail::AreTextureRegionCopyFormatsCompatible(dstFmt, srcFmt)) {
                if (ScarlettGraphicsMockEnabled()) {
                    static std::atomic<UINT64> s_fmtMismatch80{0};
                    UINT64 sample = 0;
                    if (ShouldSampleTrace(s_fmtMismatch80, sample)) {
                        pc_compat::Trace("[pc_compat] CopyTextureRegionX format guard skipped dstFmt=%u srcFmt=%u (sample=%llu)",
                                         static_cast<UINT>(dstFmt), static_cast<UINT>(srcFmt),
                                         static_cast<unsigned long long>(sample));
                    }
                    return;
                }
            }
        }
    }
    if (!self->closed && dest && source &&
        dest->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT &&
        source->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
        HRESULT readbackHr = S_OK;
        if (TryRecordPlacedBufferReadback(self, side, *dest, dstX, dstY, dstZ, *source, sourceBox, readbackHr)) {
            if (FAILED(readbackHr)) {
                self->RecordFailure("CopyTextureRegionX readback", 0x80, _ReturnAddress(),
                                    readbackHr, dstX, dstY, dstZ);
            }
            return;
        }
    }
    CommonCopyBarrierContext barrierCtx{};
    D3D12_TEXTURE_COPY_LOCATION effectiveSrc{};
    ComPtr<ID3D12Resource> stagedSrcKeepAlive;
    bool usedCpuStagedSrc = false;
    ID3D12Resource* dstNativeForMark = nullptr;
    if (!self->closed && dest && source &&
        TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled()) {
        ID3D12Resource* const dstNative = pc_compat::ScarlettResource::Unwrap(dest->pResource);
        dstNativeForMark = dstNative;
        if (dstNative && (IsBufferResourceCached(dstNative, side) || HasClearRestoreCommonTag(dstNative, side))) {
            const UINT dstSub = (dest->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
                ? dest->SubresourceIndex : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrierCtx.AddTransition(dstNative, dstSub, D3D12_RESOURCE_STATE_COPY_DEST, side);
        }
        usedCpuStagedSrc = TryStageUmaPlacedTextureSource(self, *source, effectiveSrc, stagedSrcKeepAlive);
        if (!usedCpuStagedSrc) {
            ID3D12Resource* const srcNative = pc_compat::ScarlettResource::Unwrap(source->pResource);
            if (srcNative && (IsBufferResourceCached(srcNative, side) || HasClearRestoreCommonTag(srcNative, side))) {
                const UINT srcSub = (source->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
                    ? source->SubresourceIndex : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barrierCtx.AddTransition(srcNative, srcSub, D3D12_RESOURCE_STATE_COPY_SOURCE, side);
            }
        }
    }
    const D3D12_TEXTURE_COPY_LOCATION* const srcArg = usedCpuStagedSrc ? &effectiveSrc : source;
    const HRESULT hr = !self->closed && dest && source
        ? pc_compat::native_transfer::Recorder(*self->desktop.Get(), self->transferResources,
                                               barrierCtx.count > 0u ? &CommonCopyBarrierContext::PreSync : nullptr,
                                               barrierCtx.count > 0u ? &barrierCtx : nullptr, self->cachedDesktopDevice.Get())
              .CopyTextureRegion(*dest, dstX, dstY, dstZ, *srcArg, sourceBox)
        : (self->closed ? DXGI_ERROR_INVALID_CALL : E_INVALIDARG);
    barrierCtx.Restore(self->desktop.Get());
    if (SUCCEEDED(hr)) {
        if (dstNativeForMark) {
            pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(dstNativeForMark);
        }
        if (!usedCpuStagedSrc && dstNativeForMark &&
            TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled()) {
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNativeForMark, 0ull, UINT64_MAX);
            if (source && source->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
                g_umaCopySyncTelemetry.texSubSrc.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                g_umaCopySyncTelemetry.texGpuSrc.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
    } else {
        self->RecordFailure("CopyTextureRegionX", 0x80, _ReturnAddress(), hr, dstX, dstY, dstZ);
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::CopyResourceX(
    ScarlettCommandList* self, ID3D12Resource* dest, ID3D12Resource* source)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->desktop && !self->closed) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    CommandListCoreSideState* const side = FindSideState(self);
    UINT64 dstBufferReadbackBytes = 0ull;
    if (!self->closed && dest && source) {
        ID3D12Resource* const srcNatSame = pc_compat::ScarlettResource::Unwrap(source);
        ID3D12Resource* const dstNatSame = pc_compat::ScarlettResource::Unwrap(dest);
        if (dstNatSame && dstNatSame == srcNatSame) {
            if (TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled()) {
                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNatSame, 0ull, UINT64_MAX);
            }
            return;
        }
        if (srcNatSame && dstNatSame) {
            const D3D12_RESOURCE_DESC srcD = srcNatSame->GetDesc();
            const D3D12_RESOURCE_DESC dstD = dstNatSame->GetDesc();
            if (dstD.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
                srcD.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
                !pc_compat::native_transfer::detail::AreTextureResourceCopyFormatsCompatible(dstD.Format, srcD.Format)) {
                if (ScarlettGraphicsMockEnabled()) {
                    static std::atomic<UINT64> s_fmtMismatch88{0};
                    UINT64 sample = 0;
                    if (ShouldSampleTrace(s_fmtMismatch88, sample)) {
                        pc_compat::Trace("[pc_compat] CopyResourceX format guard skipped dstFmt=%u srcFmt=%u (sample=%llu)",
                                         static_cast<UINT>(dstD.Format), static_cast<UINT>(srcD.Format),
                                         static_cast<unsigned long long>(sample));
                    }
                    return;
                }
            }
            if (dstD.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                srcD.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                srcD.Width == dstD.Width && srcD.Width > 0ull) {
                dstBufferReadbackBytes = dstD.Width;
            }
        }
    }
    if (!self->closed && dest && source && dest != source &&
        TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled()) {
        ID3D12Resource* const srcNatCheck = pc_compat::ScarlettResource::Unwrap(source);
        ID3D12Resource* const dstNatCheck = pc_compat::ScarlettResource::Unwrap(dest);
        if (srcNatCheck && dstNatCheck && srcNatCheck != dstNatCheck) {
            const D3D12_RESOURCE_DESC srcD = srcNatCheck->GetDesc();
            const D3D12_RESOURCE_DESC dstD = dstNatCheck->GetDesc();
            if (srcD.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                dstD.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                srcD.Width == dstD.Width && srcD.Width > 0ull) {
                HRESULT cpuCopyHr = S_OK;
                if (TryCopyUmaBufferFromCpuSource(self, side, dest, 0ull, source, 0ull, srcD.Width, cpuCopyHr)) {
                    if (FAILED(cpuCopyHr)) {
                        self->RecordFailure("CopyResourceX", 0x88, _ReturnAddress(), cpuCopyHr,
                                            reinterpret_cast<UINT_PTR>(dest), reinterpret_cast<UINT_PTR>(source));
                    }
                    return;
                }
            }
        }
    }
    CommonCopyBarrierContext barrierCtx{};
    ID3D12Resource* dstNativeForMark = nullptr;
    if (!self->closed && dest && source && dest != source &&
        TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled()) {
        ID3D12Resource* const dstNative = pc_compat::ScarlettResource::Unwrap(dest);
        ID3D12Resource* const srcNative = pc_compat::ScarlettResource::Unwrap(source);
        dstNativeForMark = dstNative;
        if (dstNative && (IsBufferResourceCached(dstNative, side) || HasClearRestoreCommonTag(dstNative, side))) {
            barrierCtx.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, side);
        }
        if (srcNative && (IsBufferResourceCached(srcNative, side) || HasClearRestoreCommonTag(srcNative, side))) {
            barrierCtx.AddTransition(srcNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, side);
        }
    }
    const HRESULT hr = !self->closed
        ? pc_compat::native_transfer::Recorder(*self->desktop.Get(), self->transferResources,
                                               barrierCtx.count > 0u ? &CommonCopyBarrierContext::PreSync : nullptr,
                                               barrierCtx.count > 0u ? &barrierCtx : nullptr, self->cachedDesktopDevice.Get())
              .CopyResource(dest, source)
        : DXGI_ERROR_INVALID_CALL;
    barrierCtx.Restore(self->desktop.Get());
    if (SUCCEEDED(hr)) {
        if (dstNativeForMark) {
            self->NotifyIndirectClampBarrierOrWrite(dstNativeForMark);
        } else if (dest) {
            self->NotifyIndirectClampBarrierOrWrite(pc_compat::ScarlettResource::Unwrap(dest));
        }
        if (dstNativeForMark && TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled()) {
            pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(dstNativeForMark);
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNativeForMark, 0ull, UINT64_MAX);
            if (dstBufferReadbackBytes > 0ull) {
                TryQueueBufferCpuReadback(self, side, dest, dstNativeForMark, 0ull, dstBufferReadbackBytes);
            }
        }
    } else {
        self->RecordFailure("CopyResourceX", 0x88, _ReturnAddress(), hr,
                            reinterpret_cast<UINT_PTR>(dest), reinterpret_cast<UINT_PTR>(source));
    }
}

// Xbox Scarlett ID3D12GraphicsCommandListX::CopyTextureRegionX lives at vtable +0x2A8.
void STDMETHODCALLTYPE ScarlettCommandList::CopyTextureRegionFlagsX(
    ScarlettCommandList* self, const D3D12_TEXTURE_COPY_LOCATION* dest, UINT dstX, UINT dstY, UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION* source, const D3D12_BOX* sourceBox, UINT flags)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("CopyTextureRegionFlagsX", 0x2A8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            dstX, dstY, dstZ);
        return;
    }
    if (self->desktop) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    D3D12_TEXTURE_COPY_LOCATION dstSnap{};
    D3D12_TEXTURE_COPY_LOCATION srcSnap{};
    D3D12_BOX boxSnap{};
    const bool dstOk = dest && FastSehCopyCurrentProcessMemory(&dstSnap, dest, sizeof(dstSnap));
    const bool srcOk = source && FastSehCopyCurrentProcessMemory(&srcSnap, source, sizeof(srcSnap));
    const bool hasBox = sourceBox != nullptr;
    const bool boxOk = !hasBox || FastSehCopyCurrentProcessMemory(&boxSnap, sourceBox, sizeof(boxSnap));
    HRESULT hr = E_INVALIDARG;
    ID3D12Resource* dstNative = nullptr;
    ID3D12Resource* srcNative = nullptr;
    if (dstOk && srcOk && boxOk &&
        (!hasBox || (boxSnap.left < boxSnap.right && boxSnap.top < boxSnap.bottom && boxSnap.front < boxSnap.back))) {
        if (dstSnap.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT &&
            srcSnap.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
            TryRecordPlacedBufferReadback(self, FindSideState(self), dstSnap, dstX, dstY, dstZ,
                                          srcSnap, hasBox ? &boxSnap : nullptr, hr)) {
            if (FAILED(hr)) {
                self->RecordFailure("CopyTextureRegionFlagsX readback", 0x2A8, _ReturnAddress(), hr,
                                    dstX, dstY, dstZ);
            }
            return;
        }
        dstNative = pc_compat::ScarlettResource::Unwrap(dstSnap.pResource);
        if (dstNative && srcSnap.pResource) {
            const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
            D3D12_HEAP_PROPERTIES dstHeap{};
            const bool dstReady =
                SUCCEEDED(dstNative->GetHeapProperties(&dstHeap, nullptr)) &&
                dstHeap.Type != D3D12_HEAP_TYPE_UPLOAD &&
                (dstSnap.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
                 dstSnap.SubresourceIndex < ComputeMaxTextureSubresources(dstDesc));
            if (dstReady) {
                D3D12_TEXTURE_COPY_LOCATION dstNativeLoc = dstSnap;
                D3D12_TEXTURE_COPY_LOCATION srcNativeLoc = srcSnap;
                dstNativeLoc.pResource = dstNative;
                ComPtr<ID3D12Resource> stagedSrcKeepAlive;
                const bool usedCpuStagedSrc = TryStageUmaPlacedTextureSource(
                    self, srcSnap, srcNativeLoc, stagedSrcKeepAlive);
                bool srcReady = usedCpuStagedSrc;
                if (usedCpuStagedSrc) {
                    srcNative = srcNativeLoc.pResource;
                } else {
                    srcNative = pc_compat::ScarlettResource::Unwrap(srcSnap.pResource);
                    if (srcNative) {
                        const D3D12_RESOURCE_DESC srcDesc = srcNative->GetDesc();
                        D3D12_HEAP_PROPERTIES srcHeap{};
                        srcReady =
                            SUCCEEDED(srcNative->GetHeapProperties(&srcHeap, nullptr)) &&
                            srcHeap.Type != D3D12_HEAP_TYPE_READBACK &&
                            (srcSnap.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
                             srcSnap.SubresourceIndex < ComputeMaxTextureSubresources(srcDesc));
                        srcNativeLoc.pResource = srcNative;
                    }
                }
                if (srcReady) {
                if (dstNative == srcNative &&
                    (dstNativeLoc.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
                     srcNativeLoc.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
                     dstNativeLoc.SubresourceIndex == srcNativeLoc.SubresourceIndex)) {
                    hr = S_OK;
                    if (TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled()) {
                        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                    }
                } else {
                const DXGI_FORMAT dstFmt = (dstNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
                    ? dstNativeLoc.PlacedFootprint.Footprint.Format
                    : dstDesc.Format;
                const DXGI_FORMAT srcFmt = (srcNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
                    ? srcNativeLoc.PlacedFootprint.Footprint.Format
                    : srcNative->GetDesc().Format;
                if (!pc_compat::native_transfer::detail::AreTextureRegionCopyFormatsCompatible(dstFmt, srcFmt)) {
                    hr = E_INVALIDARG;
                } else {
                const UINT dstSub = (dstNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
                    ? dstNativeLoc.SubresourceIndex : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                const UINT srcSub = (srcNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
                    ? srcNativeLoc.SubresourceIndex : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                CommandListCoreSideState* const side = FindSideState(self);
                CommonCopyBarrierContext barrierCtx{};
                if (TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled()) {
                    if (IsBufferResourceCached(dstNative, side) || HasClearRestoreCommonTag(dstNative, side)) {
                        barrierCtx.AddTransition(dstNative, dstSub, D3D12_RESOURCE_STATE_COPY_DEST, side);
                    }
                    if (!usedCpuStagedSrc &&
                        (IsBufferResourceCached(srcNative, side) || HasClearRestoreCommonTag(srcNative, side))) {
                        barrierCtx.AddTransition(srcNative, srcSub, D3D12_RESOURCE_STATE_COPY_SOURCE, side);
                    }
                }
                hr = pc_compat::native_transfer::Recorder(
                         *self->desktop.Get(), self->transferResources,
                         &CommonCopyBarrierContext::PreSync, &barrierCtx,
                         self->cachedDesktopDevice.Get())
                         .CopyTextureRegion(dstNativeLoc, dstX, dstY, dstZ,
                                            srcNativeLoc, hasBox ? &boxSnap : nullptr);
                barrierCtx.Restore(self->desktop.Get());
                if (SUCCEEDED(hr)) {
                    pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(dstNative);
                }
                if (SUCCEEDED(hr) && !usedCpuStagedSrc) {
                    pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                    if (srcSnap.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
                        g_umaCopySyncTelemetry.texSubSrc.fetch_add(1ull, std::memory_order_relaxed);
                    } else {
                        g_umaCopySyncTelemetry.texGpuSrc.fetch_add(1ull, std::memory_order_relaxed);
                    }
                }
                }
                }
                }
            }
        }
    }
    if (FAILED(hr)) {
        if (ScarlettGraphicsMockEnabled()) {
            static std::atomic<UINT64> s_copyTex2a8Skip{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(s_copyTex2a8Skip, sample)) {
                const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
                pc_compat::Trace("[pc_compat] Scarlett CopyTextureRegionFlagsX 0x2A8 skipped list=%p "
                                 "rva=0x%llX dst=%p(ok=%u nat=%p) xyz=%u,%u,%u src=%p(ok=%u nat=%p) "
                                 "box=%p flags=0x%X hr=0x%08lX (sample=%llu)",
                                 self, static_cast<unsigned long long>(rva),
                                 dest, dstOk ? 1u : 0u, dstNative,
                                 dstX, dstY, dstZ,
                                 source, srcOk ? 1u : 0u, srcNative,
                                 sourceBox, flags, static_cast<DWORD>(hr),
                                 static_cast<unsigned long long>(sample));
            }
            return;
        }
        self->RecordFailure("CopyTextureRegionFlagsX", 0x2A8, _ReturnAddress(), hr,
                            TraceArgValue(dest), TraceArgValue(source), flags);
    }
}

// Xbox Scarlett ID3D12GraphicsCommandListX::CopyResourceX lives at vtable +0x2B0.
void STDMETHODCALLTYPE ScarlettCommandList::CopyResourceFlagsX(
    ScarlettCommandList* self, ID3D12Resource* dest, ID3D12Resource* source, UINT flags)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("CopyResourceFlagsX", 0x2B0, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            TraceArgValue(dest), TraceArgValue(source), flags);
        return;
    }
    if (self->desktop) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    HRESULT hr = E_INVALIDARG;
    ID3D12Resource* const dstNative = pc_compat::ScarlettResource::Unwrap(dest);
    ID3D12Resource* const srcNative = pc_compat::ScarlettResource::Unwrap(source);
    if (dstNative && srcNative && dstNative == srcNative) {
        if (TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled()) {
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
        }
        return;
    }
    if (dstNative && srcNative && dstNative != srcNative) {
        const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
        const D3D12_RESOURCE_DESC srcDesc = srcNative->GetDesc();
        D3D12_HEAP_PROPERTIES dstHeap{};
        D3D12_HEAP_PROPERTIES srcHeap{};
        const bool heapsOk =
            SUCCEEDED(dstNative->GetHeapProperties(&dstHeap, nullptr)) &&
            SUCCEEDED(srcNative->GetHeapProperties(&srcHeap, nullptr)) &&
            dstHeap.Type != D3D12_HEAP_TYPE_UPLOAD &&
            srcHeap.Type != D3D12_HEAP_TYPE_READBACK;
        const bool dimsMatch =
            dstDesc.Dimension == srcDesc.Dimension &&
            dstDesc.Width == srcDesc.Width &&
            dstDesc.Height == srcDesc.Height &&
            dstDesc.DepthOrArraySize == srcDesc.DepthOrArraySize &&
            dstDesc.MipLevels == srcDesc.MipLevels &&
            dstDesc.SampleDesc.Count == srcDesc.SampleDesc.Count;
        const bool formatsOk =
            (dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
             srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) ||
            pc_compat::native_transfer::detail::AreTextureResourceCopyFormatsCompatible(
                dstDesc.Format, srcDesc.Format);
        if (heapsOk && dimsMatch && formatsOk) {
            CommandListCoreSideState* const side = FindSideState(self);
            HRESULT cpuCopyHr = S_OK;
            if (dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                srcDesc.Width > 0ull &&
                TryCopyUmaBufferFromCpuSource(self, side, dest, 0ull, source, 0ull, srcDesc.Width, cpuCopyHr)) {
                hr = cpuCopyHr;
            } else {
                CommonCopyBarrierContext barrierCtx{};
                if (TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled()) {
                    if (IsBufferResourceCached(dstNative, side) || HasClearRestoreCommonTag(dstNative, side)) {
                        barrierCtx.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, side);
                    }
                    if (IsBufferResourceCached(srcNative, side) || HasClearRestoreCommonTag(srcNative, side)) {
                        barrierCtx.AddTransition(srcNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                 D3D12_RESOURCE_STATE_COPY_SOURCE, side);
                    }
                }
                hr = pc_compat::native_transfer::Recorder(
                         *self->desktop.Get(), self->transferResources,
                         &CommonCopyBarrierContext::PreSync, &barrierCtx,
                         self->cachedDesktopDevice.Get())
                         .CopyResource(dstNative, srcNative);
                barrierCtx.Restore(self->desktop.Get());
                if (SUCCEEDED(hr)) {
                    pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                    if (dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && dstDesc.Width > 0ull) {
                        TryQueueBufferCpuReadback(self, side, dest, dstNative, 0ull, dstDesc.Width);
                    }
                }
            }
        }
    }
    if (FAILED(hr)) {
        if (ScarlettGraphicsMockEnabled()) {
            static std::atomic<UINT64> s_copyRes2b0Skip{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(s_copyRes2b0Skip, sample)) {
                const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
                pc_compat::Trace("[pc_compat] Scarlett CopyResourceFlagsX 0x2B0 skipped list=%p "
                                 "rva=0x%llX dst=%p(nat=%p) src=%p(nat=%p) flags=0x%X hr=0x%08lX (sample=%llu)",
                                 self, static_cast<unsigned long long>(rva),
                                 dest, dstNative, source, srcNative, flags,
                                 static_cast<DWORD>(hr), static_cast<unsigned long long>(sample));
            }
            return;
        }
        self->RecordFailure("CopyResourceFlagsX", 0x2B0, _ReturnAddress(), hr,
                            TraceArgValue(dest), TraceArgValue(source), flags);
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::ResolveSubresourceX(
    ScarlettCommandList* self, ID3D12Resource* dest, UINT destSubresource,
    ID3D12Resource* source, UINT sourceSubresource, DXGI_FORMAT format)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->desktop && !self->closed) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    CommandListCoreSideState* const side = FindSideState(self);
    CommonCopyBarrierContext barrierCtx{};
    DXGI_FORMAT resolvedFormat =
        pc_compat::TranslateScarlettFormatToDesktop(format, pc_compat::ScarlettFormatUse::RenderTarget);
    ID3D12Resource* const dstNative = (!self->closed && dest) ? pc_compat::ScarlettResource::Unwrap(dest) : nullptr;
    ID3D12Resource* const srcNative = (!self->closed && source) ? pc_compat::ScarlettResource::Unwrap(source) : nullptr;
    if (!self->closed && dstNative && srcNative && dstNative == srcNative) {
        if (TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled()) {
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
        }
        return;
    }
    bool useResolveRegion = false;
    D3D12_RECT resolveSrcRect{};
    if (!self->closed && dstNative && srcNative) {
        const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
        const D3D12_RESOURCE_DESC srcDesc = srcNative->GetDesc();
        if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            if (!pc_compat::native_transfer::detail::AreTextureResourceCopyFormatsCompatible(
                    dstDesc.Format, srcDesc.Format)) {
                if (ScarlettGraphicsMockEnabled()) {
                    static std::atomic<UINT64> s_resFmtGuard{0};
                    UINT64 sample = 0;
                    if (ShouldSampleTrace(s_resFmtGuard, sample)) {
                        pc_compat::Trace("[pc_compat] ResolveSubresourceX format guard skipped dstFmt=%u srcFmt=%u req=%u (sample=%llu)",
                                         static_cast<UINT>(dstDesc.Format), static_cast<UINT>(srcDesc.Format),
                                         static_cast<UINT>(format), static_cast<unsigned long long>(sample));
                    }
                    return;
                }
            }
            if (resolvedFormat == DXGI_FORMAT_UNKNOWN ||
                !pc_compat::native_transfer::detail::AreTextureResourceCopyFormatsCompatible(
                    dstDesc.Format, resolvedFormat)) {
                const DXGI_FORMAT standIn = pc_compat::IsTypelessDxgiFormat(dstDesc.Format)
                    ? pc_compat::ResolveScarlettQueryFormat(dstDesc.Format, false, false)
                    : dstDesc.Format;
                if (standIn != DXGI_FORMAT_UNKNOWN) {
                    resolvedFormat = standIn;
                }
            }
            const UINT dstMips = dstDesc.MipLevels > 0u ? static_cast<UINT>(dstDesc.MipLevels) : 1u;
            const UINT srcMips = srcDesc.MipLevels > 0u ? static_cast<UINT>(srcDesc.MipLevels) : 1u;
            const UINT dstMip = destSubresource % dstMips;
            const UINT srcMip = sourceSubresource % srcMips;
            const UINT64 dstW = (std::max)(1ull, dstDesc.Width >> dstMip);
            const UINT dstH = (std::max)(1u, dstDesc.Height >> dstMip);
            const UINT64 srcW = (std::max)(1ull, srcDesc.Width >> srcMip);
            const UINT srcH = (std::max)(1u, srcDesc.Height >> srcMip);
            if ((dstW != srcW || dstH != srcH) &&
                GetCachedListType(self) == D3D12_COMMAND_LIST_TYPE_DIRECT &&
                dstDesc.SampleDesc.Count == 1u && srcDesc.SampleDesc.Count > 1u &&
                resolvedFormat != DXGI_FORMAT_UNKNOWN) {
                const UINT copyW = static_cast<UINT>((std::min)(dstW, srcW));
                const UINT copyH = (std::min)(dstH, srcH);
                resolveSrcRect = D3D12_RECT{0, 0, static_cast<LONG>(copyW), static_cast<LONG>(copyH)};
                useResolveRegion = (copyW > 0u && copyH > 0u);
            }
        }
    }
    if (!self->closed && dest && source && dest != source &&
        GetCachedListType(self) == D3D12_COMMAND_LIST_TYPE_DIRECT &&
        TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled()) {
        if (dstNative && HasClearRestoreCommonTag(dstNative, side)) {
            barrierCtx.AddTransition(dstNative, destSubresource, D3D12_RESOURCE_STATE_RESOLVE_DEST, side);
        }
        if (srcNative && HasClearRestoreCommonTag(srcNative, side)) {
            barrierCtx.AddTransition(srcNative, sourceSubresource, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, side);
        }
    }
    HRESULT hr = DXGI_ERROR_INVALID_CALL;
    if (!self->closed) {
        if (useResolveRegion && self->desktop) {
            ComPtr<ID3D12GraphicsCommandList1> list1;
            if (SUCCEEDED(self->desktop.As(&list1)) && list1) {
                if (barrierCtx.count > 0u) {
                    CommonCopyBarrierContext::PreSync(self->desktop.Get(), srcNative, true, &barrierCtx);
                }
                list1->ResolveSubresourceRegion(
                    dstNative, destSubresource, 0u, 0u,
                    srcNative, sourceSubresource, &resolveSrcRect,
                    resolvedFormat, D3D12_RESOLVE_MODE_AVERAGE);
                RetainTransferResourceDedup(self->transferResources, dstNative);
                RetainTransferResourceDedup(self->transferResources, srcNative);
                hr = S_OK;
            } else {
                hr = pc_compat::native_transfer::Recorder(
                         *self->desktop.Get(), self->transferResources,
                         barrierCtx.count > 0u ? &CommonCopyBarrierContext::PreSync : nullptr,
                         barrierCtx.count > 0u ? &barrierCtx : nullptr, self->cachedDesktopDevice.Get())
                         .ResolveSubresource(dest, destSubresource, source, sourceSubresource, resolvedFormat);
            }
        } else {
            hr = pc_compat::native_transfer::Recorder(
                     *self->desktop.Get(), self->transferResources,
                     barrierCtx.count > 0u ? &CommonCopyBarrierContext::PreSync : nullptr,
                     barrierCtx.count > 0u ? &barrierCtx : nullptr, self->cachedDesktopDevice.Get())
                     .ResolveSubresource(dest, destSubresource, source, sourceSubresource, resolvedFormat);
        }
    }
    barrierCtx.Restore(self->desktop.Get());
    if (SUCCEEDED(hr)) {
        if (dest && TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled()) {
            if (ID3D12Resource* const dstNat = pc_compat::ScarlettResource::UnwrapIfMaterialized(dest)) {
                pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(dstNat);
                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNat, 0ull, UINT64_MAX);
            }
        }
    } else {
        self->RecordFailure("ResolveSubresourceX", 0x98, _ReturnAddress(), hr,
                            destSubresource, sourceSubresource, static_cast<UINT>(format));
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::ResourceBarrierX(
    ScarlettCommandList* self, UINT numBarriers, const D3D12_RESOURCE_BARRIER* barriers)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("ResourceBarrierX", 0xD0, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, numBarriers);
        return;
    }
    if (numBarriers == 0) {
        return;
    }
    if (!barriers) {
        self->RecordFailure("ResourceBarrierX", 0xD0, _ReturnAddress(), E_INVALIDARG, numBarriers);
        return;
    }
    if (self->desktop) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    CommandListCoreSideState* const side = GetOrCreateSideState(self);
    // Fast zero-EH-frame path for common single barriers on already-verified/retained resources.
    if (numBarriers == 1u && side) {
        const D3D12_COMMAND_LIST_TYPE listType = GetCachedListTypeFromSide(self, *side);
        const D3D12_RESOURCE_BARRIER& src = barriers[0];
        if (src.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            D3D12_RESOURCE_BARRIER b = src;
            if (b.Transition.pResource) {
                ID3D12Resource* const unwrapped = pc_compat::ScarlettResource::UnwrapIfMaterialized(b.Transition.pResource);
                if (!unwrapped) {
                    return;
                }
                const auto* const resMeta = side->FindVerifiedResource(unwrapped);
                if ((resMeta && resMeta->retainedInTransfer) ||
                    (IsRecentlyRetainedResource(self->transferResources, unwrapped) &&
                     (self->cachedDesktopDevice != nullptr || resMeta != nullptr))) {
                    if (!resMeta) {
                        side->RecordVerifiedResource(unwrapped, nullptr, true);
                    }
                    b.Transition.pResource = unwrapped;
                    const TransitionBarrierAction action =
                        ClassifyAndSanitizeTransitionBarrier(side, unwrapped, listType, b);
                    if (action == TransitionBarrierAction::Skip) {
                        return;
                    }
                    if (action == TransitionBarrierAction::ConvertToTargetedUav) {
                        if (listType != D3D12_COMMAND_LIST_TYPE_COPY) {
                            D3D12_RESOURCE_BARRIER uavBarrier{};
                            uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                            uavBarrier.UAV.pResource = unwrapped;
                            EnqueueNativeBarrier(self, *side, uavBarrier);
                        }
                        GetTelemetryCollector().IncBarriers();
                        return;
                    }
                    if (action == TransitionBarrierAction::ConvertToGlobalUav) {
                        if (listType != D3D12_COMMAND_LIST_TYPE_COPY) {
                            D3D12_RESOURCE_BARRIER uavBarrier{};
                            uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                            uavBarrier.UAV.pResource = nullptr;
                            EnqueueNativeBarrier(self, *side, uavBarrier);
                        }
                        GetTelemetryCollector().IncBarriers();
                        return;
                    }
                    EnqueueNativeBarrier(self, *side, b);
                    return;
                }
            }
        } else if (src.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
                return;
            }
            D3D12_RESOURCE_BARRIER b = src;
            b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            if (!b.UAV.pResource) {
                EnqueueNativeBarrier(self, *side, b);
                return;
            }
            ID3D12Resource* const unwrapped = pc_compat::ScarlettResource::UnwrapIfMaterialized(b.UAV.pResource);
            if (!unwrapped) {
                return;
            }
            const auto* const resMeta = side->FindVerifiedResource(unwrapped);
            if (resMeta && resMeta->retainedInTransfer) {
                if (IsUploadOrReadbackHeapResource(unwrapped, side)) {
                    return;
                }
                b.UAV.pResource = unwrapped;
                EnqueueNativeBarrier(self, *side, b);
                return;
            }
        }
    }
    ResourceBarrierSlowPath(self, side, numBarriers, barriers, _ReturnAddress());
}

// Scarlett ID3D12GraphicsCommandListX::CopyMemoryToMemory lives at vtable +0x1F0.
void STDMETHODCALLTYPE ScarlettCommandList::CopyMemoryToMemoryX(
    ScarlettCommandList* self, UINT64 dstAddress, UINT64 srcAddress, UINT64 sizeInBytes, UINT flags)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("CopyMemoryToMemoryX", 0x1F0, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, sizeInBytes);
        return;
    }
    bool copied = false;
    if (dstAddress && srcAddress && sizeInBytes > 0ull && sizeInBytes <= (64ull * 1024ull * 1024ull)) {
        copied = MirrorScarlettUmaCpuToCpu(dstAddress, 0ull, srcAddress, 0ull, sizeInBytes);
        if (copied) {
            ++self->cpuCopyMutationEpoch;
            self->NotifyIndirectClampBarrierOrWrite(nullptr);
        }
    }
    GetTelemetryCollector().IncCopyMem();
    static std::atomic<UINT64> copyMemCount{0};
    UINT64 sample = 0;
    if (ShouldEmitHotDebugTrace() && ShouldSampleTrace(copyMemCount, sample)) {
        pc_compat::Trace("[pc_compat] Scarlett CopyMemoryToMemoryX dst=0x%llX src=0x%llX bytes=0x%llX flags=0x%X copied=%u (sample=%llu)",
                         static_cast<unsigned long long>(dstAddress),
                         static_cast<unsigned long long>(srcAddress),
                         static_cast<unsigned long long>(sizeInBytes),
                         flags, copied ? 1u : 0u,
                         static_cast<unsigned long long>(sample));
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::BarrierX(
    ScarlettCommandList* self, UINT32 numBarrierGroups, const void* barrierGroups)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, numBarrierGroups);
        return;
    }
    if (numBarrierGroups == 0) {
        return;
    }
    if (!barrierGroups) {
        self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), E_INVALIDARG, numBarrierGroups);
        return;
    }
    if (self->desktop) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    const bool mockEnabled = ScarlettGraphicsMockEnabled();
    const bool emitTrace = ShouldEmitHotDebugTrace();
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListType(self);
    CommandListCoreSideState* const side = GetOrCreateSideState(self);
    static_assert(sizeof(ScarlettBarrierGroup) == sizeof(D3D12_BARRIER_GROUP));
    static_assert(sizeof(D3D12_GLOBAL_BARRIER) == 16u);
    static_assert(sizeof(D3D12_TEXTURE_BARRIER) == 64u);
    static_assert(sizeof(D3D12_BUFFER_BARRIER) == 40u);

    constexpr uint32_t kWriteAccessMask =
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RENDER_TARGET) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_UNORDERED_ACCESS) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_STREAM_OUTPUT) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_COPY_DEST) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RESOLVE_DEST) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_DECODE_WRITE) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_PROCESS_WRITE) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_ENCODE_WRITE);
    auto isWriteAccess = [](D3D12_BARRIER_ACCESS access) noexcept -> bool {
        return access != D3D12_BARRIER_ACCESS_NO_ACCESS &&
               (static_cast<uint32_t>(access) & kWriteAccessMask) != 0u;
    };
    auto isWriteLayout = [](D3D12_BARRIER_LAYOUT desktopLayout) noexcept -> bool {
        switch (desktopLayout) {
        case D3D12_BARRIER_LAYOUT_RENDER_TARGET:
        case D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS:
        case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS:
        case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS:
        case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE:
        case D3D12_BARRIER_LAYOUT_COPY_DEST:
        case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST:
        case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_DEST:
        case D3D12_BARRIER_LAYOUT_RESOLVE_DEST:
        case D3D12_BARRIER_LAYOUT_VIDEO_DECODE_WRITE:
        case D3D12_BARRIER_LAYOUT_VIDEO_PROCESS_WRITE:
        case D3D12_BARRIER_LAYOUT_VIDEO_ENCODE_WRITE:
            return true;
        default:
            return false;
        }
    };
    auto isCommonLayout = [](D3D12_BARRIER_LAYOUT desktopLayout) noexcept -> bool {
        switch (desktopLayout) {
        case D3D12_BARRIER_LAYOUT_COMMON:
        case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON:
        case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON:
            return true;
        default:
            return false;
        }
    };
    auto isBeginSplit = [](D3D12_BARRIER_SYNC syncAfter) noexcept -> bool {
        return syncAfter == D3D12_BARRIER_SYNC_SPLIT;
    };
    auto isEndSplit = [](D3D12_BARRIER_SYNC syncBefore, D3D12_BARRIER_SYNC syncAfter) noexcept -> bool {
        return syncBefore == D3D12_BARRIER_SYNC_SPLIT &&
               syncAfter != D3D12_BARRIER_SYNC_NONE &&
               syncAfter != D3D12_BARRIER_SYNC_SPLIT;
    };

    auto& aliasReg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    const bool hasActiveAliasTwins = mockEnabled && aliasReg.HasActiveTwins();
    UINT32 globalCount = 0;
    UINT32 textureCount = 0;
    UINT32 bufferCount = 0;
    UINT32 targetedUavEmitted = 0;
    UINT32 aliasInvalidated = 0;
    bool needGlobalUav = (numBarrierGroups > 64u);
    bool retainedAnyTransfer = false;
    const UINT32 totalGroups = (std::min)(numBarrierGroups, 64u);
    const auto* const rawGroups = static_cast<const ScarlettBarrierGroup*>(barrierGroups);
    for (UINT32 gBase = 0u; gBase < totalGroups; gBase += 16u) {
        const UINT32 chunkGroups = (std::min)(16u, totalGroups - gBase);
        ScarlettBarrierGroup inspected[16]{};
        if (!FastSehCopyCurrentProcessMemory(
                inspected, rawGroups + gBase,
                static_cast<SIZE_T>(chunkGroups) * sizeof(ScarlettBarrierGroup))) {
            self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), E_INVALIDARG, numBarrierGroups,
                                reinterpret_cast<UINT_PTR>(barrierGroups));
            return;
        }
        for (UINT32 i = 0u; i < chunkGroups; ++i) {
            const auto& g = inspected[i];
            if (g.type > 2u || (g.numBarriers != 0u && !g.barriers)) {
                self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), E_INVALIDARG,
                                    numBarrierGroups, g.type, g.numBarriers);
                return;
            }
            if (g.type == 0u) globalCount += g.numBarriers;
            else if (g.type == 1u) textureCount += g.numBarriers;
            else bufferCount += g.numBarriers;

            const bool skipGpuBarriersForGroup =
                needGlobalUav || listType == D3D12_COMMAND_LIST_TYPE_COPY;
            if (!mockEnabled || g.numBarriers == 0u || !self->desktop ||
                (skipGpuBarriersForGroup && !(g.type == 1u && hasActiveAliasTwins))) {
                continue;
            }
            if (g.numBarriers > 256u) {
                needGlobalUav = true;
            }
            const UINT32 capBarriers = (std::min)(g.numBarriers, 256u);
            if (g.type == 0u) {
                const auto* const srcArr = static_cast<const D3D12_GLOBAL_BARRIER*>(g.barriers);
                for (UINT32 bBase = 0u; bBase < capBarriers && !needGlobalUav; bBase += 32u) {
                    const UINT32 cnt = (std::min)(32u, capBarriers - bBase);
                    D3D12_GLOBAL_BARRIER items[32]{};
                    if (!FastSehCopyCurrentProcessMemory(
                            items, srcArr + bBase, static_cast<SIZE_T>(cnt) * sizeof(D3D12_GLOBAL_BARRIER))) {
                        needGlobalUav = true;
                        break;
                    }
                    for (UINT32 j = 0u; j < cnt; ++j) {
                        const auto& gb = items[j];
                        if (gb.SyncBefore == D3D12_BARRIER_SYNC_NONE || isBeginSplit(gb.SyncAfter)) {
                            continue;
                        }
                        bool needsSync = false;
                        if (isEndSplit(gb.SyncBefore, gb.SyncAfter)) {
                            needsSync = true;
                        } else if (gb.SyncAfter == D3D12_BARRIER_SYNC_NONE) {
                            needsSync = isWriteAccess(gb.AccessBefore) ||
                                        gb.AccessBefore == D3D12_BARRIER_ACCESS_COMMON;
                        } else {
                            const bool commonGlobal =
                                gb.AccessBefore == D3D12_BARRIER_ACCESS_COMMON ||
                                gb.AccessAfter == D3D12_BARRIER_ACCESS_COMMON;
                            const bool execOnly =
                                gb.AccessBefore == D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                gb.AccessAfter == D3D12_BARRIER_ACCESS_NO_ACCESS;
                            const bool indirectAfter =
                                gb.AccessAfter != D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                ((static_cast<uint32_t>(gb.AccessAfter) &
                                  static_cast<uint32_t>(D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT)) != 0u);
                            needsSync = isWriteAccess(gb.AccessBefore) || isWriteAccess(gb.AccessAfter) ||
                                        commonGlobal || execOnly || indirectAfter;
                        }
                        if (needsSync) {
                            needGlobalUav = true;
                            break;
                        }
                    }
                }
            } else if (g.type == 1u) {
                const auto* const srcArr = static_cast<const D3D12_TEXTURE_BARRIER*>(g.barriers);
                for (UINT32 bBase = 0u; bBase < capBarriers && (!needGlobalUav || hasActiveAliasTwins); bBase += 16u) {
                    const UINT32 cnt = (std::min)(16u, capBarriers - bBase);
                    D3D12_TEXTURE_BARRIER items[16]{};
                    if (!FastSehCopyCurrentProcessMemory(
                            items, srcArr + bBase, static_cast<SIZE_T>(cnt) * sizeof(D3D12_TEXTURE_BARRIER))) {
                        needGlobalUav = true;
                        break;
                    }
                    for (UINT32 j = 0u; j < cnt; ++j) {
                        const auto& tb = items[j];
                        // Normalize Xbox tail layouts (30/31/32) before classifying write/common state.
                        const D3D12_BARRIER_LAYOUT layoutBefore =
                            pc_compat::TranslateScarlettBarrierLayoutToDesktop(tb.LayoutBefore);
                        const D3D12_BARRIER_LAYOUT layoutAfter =
                            pc_compat::TranslateScarlettBarrierLayoutToDesktop(tb.LayoutAfter);
                        const bool priorWrite =
                            tb.SyncBefore != D3D12_BARRIER_SYNC_NONE &&
                            (isWriteAccess(tb.AccessBefore) || isWriteLayout(layoutBefore));
                        ID3D12Resource* unwrapped = nullptr;
                        bool unwrappedQueried = false;
                        if (hasActiveAliasTwins && priorWrite && tb.pResource != nullptr) {
                            unwrapped = pc_compat::ScarlettResource::UnwrapIfMaterialized(tb.pResource);
                            unwrappedQueried = true;
                            if (unwrapped && aliasReg.MayBeTrackedSource(unwrapped)) {
                                aliasReg.MarkSourceWritten(unwrapped);
                                ++aliasInvalidated;
                            }
                        }
                        if (needGlobalUav || listType == D3D12_COMMAND_LIST_TYPE_COPY) {
                            continue;
                        }
                        if (tb.SyncBefore == D3D12_BARRIER_SYNC_NONE || isBeginSplit(tb.SyncAfter)) {
                            continue;
                        }
                        bool needsSync = false;
                        if (isEndSplit(tb.SyncBefore, tb.SyncAfter)) {
                            needsSync = isWriteLayout(layoutBefore) || isCommonLayout(layoutBefore) ||
                                        isWriteAccess(tb.AccessAfter) || isWriteLayout(layoutAfter) ||
                                        tb.AccessAfter == D3D12_BARRIER_ACCESS_COMMON;
                        } else if (tb.SyncAfter == D3D12_BARRIER_SYNC_NONE) {
                            needsSync = priorWrite || tb.AccessBefore == D3D12_BARRIER_ACCESS_COMMON;
                        } else {
                            const bool commonTex =
                                tb.AccessBefore == D3D12_BARRIER_ACCESS_COMMON ||
                                tb.AccessAfter == D3D12_BARRIER_ACCESS_COMMON;
                            const bool execOnly =
                                tb.AccessBefore == D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                tb.AccessAfter == D3D12_BARRIER_ACCESS_NO_ACCESS;
                            needsSync = isWriteAccess(tb.AccessBefore) || isWriteAccess(tb.AccessAfter) ||
                                        isWriteLayout(layoutBefore) || isWriteLayout(layoutAfter) ||
                                        commonTex || execOnly;
                        }
                        if (!needsSync) {
                            continue;
                        }
                        if (!tb.pResource) {
                            needGlobalUav = true;
                            if (!hasActiveAliasTwins) {
                                break;
                            }
                            continue;
                        }
                        if (!unwrappedQueried) {
                            unwrapped = pc_compat::ScarlettResource::UnwrapIfMaterialized(tb.pResource);
                        }
                        if (!unwrapped) {
                            needGlobalUav = true;
                            if (!hasActiveAliasTwins) {
                                break;
                            }
                            continue;
                        }
                        if (IsUploadOrReadbackHeapResource(unwrapped, side)) {
                            continue;
                        }
                        if (ResourceAllowsUavCached(unwrapped, side)) {
                            RetainTransferResourceDedup(self->transferResources, unwrapped);
                            retainedAnyTransfer = true;
                            D3D12_RESOURCE_BARRIER uavBarrier{};
                            uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                            uavBarrier.UAV.pResource = unwrapped;
                            if (side) {
                                EnqueueNativeBarrier(self, *side, uavBarrier);
                            } else {
                                self->desktop->ResourceBarrier(1u, &uavBarrier);
                            }
                            ++targetedUavEmitted;
                        } else {
                            // Non-UAV textures (depth/stencil, MSAA, BC, sRGB) keep the host COMMON
                            // resting invariant and order through a global UAV barrier.
                            needGlobalUav = true;
                            if (!hasActiveAliasTwins) {
                                break;
                            }
                        }
                    }
                }
            } else {
                const auto* const srcArr = static_cast<const D3D12_BUFFER_BARRIER*>(g.barriers);
                for (UINT32 bBase = 0u; bBase < capBarriers && !needGlobalUav; bBase += 32u) {
                    const UINT32 cnt = (std::min)(32u, capBarriers - bBase);
                    D3D12_BUFFER_BARRIER items[32]{};
                    if (!FastSehCopyCurrentProcessMemory(
                            items, srcArr + bBase, static_cast<SIZE_T>(cnt) * sizeof(D3D12_BUFFER_BARRIER))) {
                        needGlobalUav = true;
                        break;
                    }
                    for (UINT32 j = 0u; j < cnt; ++j) {
                        const auto& bb = items[j];
                        if (bb.SyncBefore == D3D12_BARRIER_SYNC_NONE || isBeginSplit(bb.SyncAfter)) {
                            continue;
                        }
                        const bool indirectAfter =
                            bb.AccessAfter != D3D12_BARRIER_ACCESS_NO_ACCESS &&
                            ((static_cast<uint32_t>(bb.AccessAfter) &
                              static_cast<uint32_t>(D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT)) != 0u);
                        bool needsSync = false;
                        if (isEndSplit(bb.SyncBefore, bb.SyncAfter)) {
                            needsSync = true;
                        } else if (bb.SyncAfter == D3D12_BARRIER_SYNC_NONE) {
                            needsSync = isWriteAccess(bb.AccessBefore) ||
                                        bb.AccessBefore == D3D12_BARRIER_ACCESS_COMMON;
                        } else {
                            const bool commonBuf =
                                bb.AccessBefore == D3D12_BARRIER_ACCESS_COMMON ||
                                bb.AccessAfter == D3D12_BARRIER_ACCESS_COMMON;
                            const bool execOnly =
                                bb.AccessBefore == D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                bb.AccessAfter == D3D12_BARRIER_ACCESS_NO_ACCESS;
                            needsSync = isWriteAccess(bb.AccessBefore) || isWriteAccess(bb.AccessAfter) ||
                                        commonBuf || indirectAfter || execOnly;
                        }
                        if (!needsSync) {
                            continue;
                        }
                        if (indirectAfter) {
                            needGlobalUav = true;
                            break;
                        }
                        if (!bb.pResource) {
                            needGlobalUav = true;
                            break;
                        }
                        ID3D12Resource* const unwrapped = pc_compat::ScarlettResource::UnwrapIfMaterialized(bb.pResource);
                        if (!unwrapped) {
                            needGlobalUav = true;
                            break;
                        }
                        if (IsUploadOrReadbackHeapResource(unwrapped, side)) {
                            continue;
                        }
                        if (ResourceAllowsUavCached(unwrapped, side)) {
                            RetainTransferResourceDedup(self->transferResources, unwrapped);
                            retainedAnyTransfer = true;
                            D3D12_RESOURCE_BARRIER uavBarrier{};
                            uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                            uavBarrier.UAV.pResource = unwrapped;
                            if (side) {
                                EnqueueNativeBarrier(self, *side, uavBarrier);
                            } else {
                                self->desktop->ResourceBarrier(1u, &uavBarrier);
                            }
                            ++targetedUavEmitted;
                        } else {
                            needGlobalUav = true;
                            break;
                        }
                    }
                }
            }
        }
    }
    if (retainedAnyTransfer) {
        MarkListDirty(self, kDirtyTransfers);
    }
    if (mockEnabled) {
        self->NotifyIndirectClampBarrierOrWrite(nullptr);
        if (needGlobalUav && self->desktop &&
            listType != D3D12_COMMAND_LIST_TYPE_COPY) {
            D3D12_RESOURCE_BARRIER uavBarrier{};
            uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            uavBarrier.UAV.pResource = nullptr;
            if (side) {
                EnqueueNativeBarrier(self, *side, uavBarrier);
            } else {
                self->desktop->ResourceBarrier(1u, &uavBarrier);
            }
        }
        GetTelemetryCollector().IncBarriers();
        static std::atomic<UINT64> s_calls{0};
        if (emitTrace) {
            const UINT64 seq = s_calls.fetch_add(1, std::memory_order_relaxed) + 1;
            if (seq <= 16 || (seq & (seq - 1)) == 0) {
                pc_compat::Trace("[pc_compat] Scarlett BarrierX 0x490 uav seq=%llu list=%p groups=%u "
                                 "global=%u tex=%u buf=%u targeted=%u globUav=%u aliasInv=%u",
                                 static_cast<unsigned long long>(seq), self, numBarrierGroups,
                                 globalCount, textureCount, bufferCount,
                                 targetedUavEmitted, needGlobalUav ? 1u : 0u, aliasInvalidated);
            }
        }
        return;
    }
    FlushPendingBarriersIfAny(self);
    self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), E_NOTIMPL,
                        numBarrierGroups, textureCount, bufferCount);
}

namespace {

HRESULT STDMETHODCALLTYPE ScarlettCommandListGetPrivateData(
    ScarlettCommandList* self, REFGUID guid, UINT* pDataSize, void* pData)
{
    if (!self || !self->desktop) {
        return E_POINTER;
    }
    return self->desktop->GetPrivateData(guid, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandListSetPrivateData(
    ScarlettCommandList* self, REFGUID guid, UINT dataSize, const void* pData)
{
    if (!self || !self->desktop) {
        return E_POINTER;
    }
    return self->desktop->SetPrivateData(guid, dataSize, pData);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandListSetPrivateDataInterface(
    ScarlettCommandList* self, REFGUID guid, const IUnknown* pData)
{
    if (!self || !self->desktop) {
        return E_POINTER;
    }
    return self->desktop->SetPrivateDataInterface(guid, pData);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandListSetName(
    ScarlettCommandList* self, LPCWSTR name)
{
    if (!self || !self->desktop) {
        return E_POINTER;
    }
    return self->desktop->SetName(name);
}

D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE ScarlettCommandListGetType(
    ScarlettCommandList* self)
{
    if (!self || !self->desktop) {
        return D3D12_COMMAND_LIST_TYPE_DIRECT;
    }
    return GetCachedListType(self);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandListGetDevice(
    ScarlettCommandList* self, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!self || !self->desktop) {
        return E_POINTER;
    }
    if (self->cachedDesktopDevice) {
        const HRESULT hr = self->cachedDesktopDevice->QueryInterface(iid, out);
        if (SUCCEEDED(hr)) {
            return hr;
        }
    }
    return self->desktop->GetDevice(iid, out);
}

__declspec(noinline) bool TrySehQueryInterfaceQueryHeap(
    void* candidate, ID3D12QueryHeap** outHeap) noexcept
{
    if (!candidate || !outHeap) {
        return false;
    }
    *outHeap = nullptr;
    __try {
        void* const vtbl = *reinterpret_cast<void* const*>(candidate);
        if (!vtbl) {
            return false;
        }
        volatile FARPROC qiSlot = *reinterpret_cast<const FARPROC*>(vtbl);
        if (!qiSlot) {
            return false;
        }
        ID3D12QueryHeap* resolved = nullptr;
        const HRESULT hr = static_cast<IUnknown*>(candidate)->QueryInterface(
            __uuidof(ID3D12QueryHeap), reinterpret_cast<void**>(&resolved));
        if (SUCCEEDED(hr) && resolved) {
            *outHeap = resolved;
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outHeap = nullptr;
        return false;
    }
}

bool TryAcquireNativeQueryHeap(
    ScarlettCommandList* self, void* rawHeap, ComPtr<ID3D12QueryHeap>& outHeap) noexcept
{
    outHeap.Reset();
    if (!self || !self->desktop || !rawHeap) {
        return false;
    }
    ID3D12QueryHeap* rawResolved = nullptr;
    if (!TrySehQueryInterfaceQueryHeap(rawHeap, &rawResolved) || !rawResolved) {
        return false;
    }
    outHeap.Attach(rawResolved);
    ComPtr<ID3D12Device> heapDev;
    if (FAILED(outHeap->GetDevice(IID_PPV_ARGS(heapDev.GetAddressOf()))) || !heapDev) {
        outHeap.Reset();
        return false;
    }
    ID3D12Device* expectedDev = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> listDev;
    if (!expectedDev && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(listDev.GetAddressOf())))) {
        expectedDev = listDev.Get();
    }
    if (expectedDev && heapDev.Get() != expectedDev) {
        ComPtr<IUnknown> heapId;
        ComPtr<IUnknown> expectedId;
        if (FAILED(heapDev.As(&heapId)) || FAILED(expectedDev->QueryInterface(IID_PPV_ARGS(expectedId.GetAddressOf()))) ||
            heapId.Get() != expectedId.Get()) {
            outHeap.Reset();
            return false;
        }
    }
    return true;
}

constexpr D3D12_QUERY_TYPE kQueryTypeCopyQueueTimestamp = static_cast<D3D12_QUERY_TYPE>(8);

UINT64 QueryTypeResultStrideBytes(D3D12_QUERY_TYPE type) noexcept
{
    switch (type) {
    case D3D12_QUERY_TYPE_OCCLUSION:
    case D3D12_QUERY_TYPE_BINARY_OCCLUSION:
    case D3D12_QUERY_TYPE_TIMESTAMP:
    case kQueryTypeCopyQueueTimestamp:
        return sizeof(UINT64);
    case D3D12_QUERY_TYPE_PIPELINE_STATISTICS:
        return sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
    case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0:
    case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM1:
    case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM2:
    case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3:
        return sizeof(D3D12_QUERY_DATA_SO_STATISTICS);
    default:
        return 0ull;
    }
}

bool IsQueryTypeAllowedOnList(
    D3D12_QUERY_TYPE type, D3D12_COMMAND_LIST_TYPE listType, bool isBegin) noexcept
{
    if (isBegin &&
        (type == D3D12_QUERY_TYPE_TIMESTAMP || type == kQueryTypeCopyQueueTimestamp)) {
        return false;
    }
    if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
        return type == kQueryTypeCopyQueueTimestamp;
    }
    if (listType == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return type == D3D12_QUERY_TYPE_TIMESTAMP ||
               type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
    }
    if (listType == D3D12_COMMAND_LIST_TYPE_DIRECT || listType == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
        return type == D3D12_QUERY_TYPE_OCCLUSION ||
               type == D3D12_QUERY_TYPE_BINARY_OCCLUSION ||
               type == D3D12_QUERY_TYPE_TIMESTAMP ||
               type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS ||
               type == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 ||
               type == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM1 ||
               type == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM2 ||
               type == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3;
    }
    return false;
}

void RetainQueryHeapDedup(
    CommandListCoreSideState* side, ID3D12QueryHeap* heap) noexcept
{
    if (!side || !heap) {
        return;
    }
    for (const auto& existing : side->retainedQueryHeaps) {
        if (existing.Get() == heap) {
            return;
        }
    }
    try {
        side->retainedQueryHeaps.emplace_back(heap);
    } catch (const std::bad_alloc&) {
    }
}

void STDMETHODCALLTYPE VTableBeginQueryX(
    ScarlettCommandList* self, void* pQueryHeap, UINT rawType, UINT index)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("BeginQueryX", 0xE0, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, rawType, index);
        return;
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    const auto type = static_cast<D3D12_QUERY_TYPE>(rawType);
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListType(self);
    ComPtr<ID3D12QueryHeap> nativeHeap;
    if (TryAcquireNativeQueryHeap(self, pQueryHeap, nativeHeap)) {
        if (IsQueryTypeAllowedOnList(type, listType, /*isBegin=*/true)) {
            self->desktop->BeginQuery(nativeHeap.Get(), type, index);
            RetainQueryHeapDedup(GetOrCreateSideState(self), nativeHeap.Get());
        }
        return;
    }
    if (!ScarlettGraphicsMockEnabled()) {
        self->RecordFailure("BeginQueryX", 0xE0, _ReturnAddress(), E_INVALIDARG,
                            TraceArgValue(pQueryHeap), rawType, index);
    }
}

void STDMETHODCALLTYPE VTableEndQueryX(
    ScarlettCommandList* self, void* pQueryHeap, UINT rawType, UINT index)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("EndQueryX", 0xE8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, rawType, index);
        return;
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    const auto type = static_cast<D3D12_QUERY_TYPE>(rawType);
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListType(self);
    ComPtr<ID3D12QueryHeap> nativeHeap;
    if (TryAcquireNativeQueryHeap(self, pQueryHeap, nativeHeap)) {
        if (IsQueryTypeAllowedOnList(type, listType, /*isBegin=*/false)) {
            self->desktop->EndQuery(nativeHeap.Get(), type, index);
            RetainQueryHeapDedup(GetOrCreateSideState(self), nativeHeap.Get());
        }
        return;
    }
    if (!ScarlettGraphicsMockEnabled()) {
        self->RecordFailure("EndQueryX", 0xE8, _ReturnAddress(), E_INVALIDARG,
                            TraceArgValue(pQueryHeap), rawType, index);
    }
}

void STDMETHODCALLTYPE VTableResolveQueryDataX(
    ScarlettCommandList* self, void* pQueryHeap, UINT rawType, UINT startIndex,
    UINT numQueries, void* pDestinationBuffer, UINT64 alignedDestinationBufferOffset)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("ResolveQueryDataX", 0xF0, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            rawType, startIndex, numQueries);
        return;
    }
    if (self->desktop) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    if (numQueries == 0u) {
        return;
    }
    const auto type = static_cast<D3D12_QUERY_TYPE>(rawType);
    const UINT64 strideBytes = QueryTypeResultStrideBytes(type);
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListType(self);
    CommandListCoreSideState* const side = GetOrCreateSideState(self);
    auto* const rawDstRes = static_cast<ID3D12Resource*>(pDestinationBuffer);
    auto* const dstProxy = rawDstRes ? pc_compat::ScarlettResource::TryFromResource(rawDstRes) : nullptr;
    ID3D12Resource* const dstNative = rawDstRes ? pc_compat::ScarlettResource::Unwrap(rawDstRes) : nullptr;

    ComPtr<ID3D12QueryHeap> nativeHeap;
    const bool hasNativeHeap = TryAcquireNativeQueryHeap(self, pQueryHeap, nativeHeap);
    if (hasNativeHeap && dstNative && strideBytes > 0ull &&
        IsQueryTypeAllowedOnList(type, listType, /*isBegin=*/false) &&
        (alignedDestinationBufferOffset % 8ull) == 0ull &&
        numQueries <= (UINT64_MAX / strideBytes)) {
        const UINT64 totalBytes = static_cast<UINT64>(numQueries) * strideBytes;
        const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
        D3D12_HEAP_PROPERTIES dstHeap{};
        if (dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            alignedDestinationBufferOffset <= dstDesc.Width &&
            totalBytes <= dstDesc.Width - alignedDestinationBufferOffset &&
            SUCCEEDED(dstNative->GetHeapProperties(&dstHeap, nullptr)) &&
            dstHeap.Type != D3D12_HEAP_TYPE_UPLOAD &&
            dstHeap.Type != D3D12_HEAP_TYPE_GPU_UPLOAD) {
            CommonCopyBarrierContext barrierCtx{};
            barrierCtx.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                     D3D12_RESOURCE_STATE_COPY_DEST, side);
            if (barrierCtx.count > 0u) {
                CommonCopyBarrierContext::PreSync(self->desktop.Get(), dstNative, false, &barrierCtx);
            }
            self->desktop->ResolveQueryData(
                nativeHeap.Get(), type, startIndex, numQueries,
                dstNative, alignedDestinationBufferOffset);
            barrierCtx.Restore(self->desktop.Get());
            RetainQueryHeapDedup(side, nativeHeap.Get());
            RetainTransferResourceDedup(self->transferResources, dstNative);
            const UINT64 markEnd = (totalBytes > UINT64_MAX - alignedDestinationBufferOffset)
                ? UINT64_MAX : (alignedDestinationBufferOffset + totalBytes);
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
                dstNative, alignedDestinationBufferOffset, markEnd);
            if (dstProxy && dstProxy->ActiveCpuAddress()) {
                TryQueueBufferCpuReadback(
                    self, side, rawDstRes, dstNative,
                    alignedDestinationBufferOffset, totalBytes, /*forceSmallDefault=*/true);
            }
            return;
        }
    }

    if (!ScarlettGraphicsMockEnabled()) {
        self->RecordFailure("ResolveQueryDataX", 0xF0, _ReturnAddress(), E_INVALIDARG,
                            rawType, startIndex, numQueries);
        return;
    }

    // Deterministic plausible fallback for mock or unbacked query heaps.
    if (strideBytes == 0ull || numQueries > 4096u) {
        return;
    }
    const UINT64 totalBytes = static_cast<UINT64>(numQueries) * strideBytes;
    if (totalBytes == 0ull || totalBytes > (512ull * 1024ull)) {
        return;
    }
    std::vector<std::byte> fallbackBytes;
    try {
        fallbackBytes.assign(static_cast<size_t>(totalBytes), std::byte{0});
    } catch (const std::bad_alloc&) {
        return;
    }
    if (type == D3D12_QUERY_TYPE_OCCLUSION ||
        type == D3D12_QUERY_TYPE_BINARY_OCCLUSION ||
        type == D3D12_QUERY_TYPE_TIMESTAMP ||
        type == kQueryTypeCopyQueueTimestamp) {
        const UINT64 baseQpc = (type == D3D12_QUERY_TYPE_TIMESTAMP || type == kQueryTypeCopyQueueTimestamp)
            ? QueryPerfNow() : 0ull;
        for (UINT i = 0u; i < numQueries; ++i) {
            UINT64 val = 0ull;
            if (type == D3D12_QUERY_TYPE_OCCLUSION) {
                val = 1ull << 20u;
            } else if (type == D3D12_QUERY_TYPE_BINARY_OCCLUSION) {
                val = 1ull;
            } else {
                val = baseQpc + static_cast<UINT64>(i);
            }
            std::memcpy(fallbackBytes.data() + static_cast<size_t>(i) * sizeof(UINT64), &val, sizeof(val));
        }
    }
    if (dstProxy && dstProxy->ActiveCpuAddress()) {
        const UINT64 cpuBytes = dstProxy->ActiveCpuBytes();
        if (alignedDestinationBufferOffset <= cpuBytes &&
            totalBytes <= cpuBytes - alignedDestinationBufferOffset) {
            const UINT64 rawDstAddr = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(dstProxy->ActiveCpuAddress()));
            if (WriteToScarlettUmaCpu(rawDstAddr, alignedDestinationBufferOffset, fallbackBytes.data(), totalBytes)) {
                dstProxy->MarkCpuDirty();
                ++self->cpuCopyMutationEpoch;
            }
        }
    }
    if (dstNative && self->desktop) {
        const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
        D3D12_HEAP_PROPERTIES dstHeap{};
        if (dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            alignedDestinationBufferOffset <= dstDesc.Width &&
            totalBytes <= dstDesc.Width - alignedDestinationBufferOffset &&
            SUCCEEDED(dstNative->GetHeapProperties(&dstHeap, nullptr)) &&
            dstHeap.Type != D3D12_HEAP_TYPE_UPLOAD &&
            dstHeap.Type != D3D12_HEAP_TYPE_GPU_UPLOAD) {
            ID3D12Device* dev = self->cachedDesktopDevice.Get();
            ComPtr<ID3D12Device> fetchedDev;
            if (!dev && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fetchedDev.GetAddressOf())))) {
                dev = fetchedDev.Get();
            }
            ComPtr<ID3D12Resource> stagingRes;
            std::byte* stagingPtr = nullptr;
            UINT64 stagingOffset = 0ull;
            bool needsUnmap = false;
            if (dev && UmaCopyStagingPool::Instance().AcquireSlice(
                    dev, totalBytes, 8ull, true, stagingRes, stagingPtr, stagingOffset, needsUnmap) &&
                stagingRes && stagingPtr) {
                std::memcpy(stagingPtr, fallbackBytes.data(), static_cast<size_t>(totalBytes));
                if (needsUnmap) {
                    const D3D12_RANGE wr{0u, static_cast<SIZE_T>(totalBytes)};
                    stagingRes->Unmap(0u, &wr);
                }
                CommonCopyBarrierContext barrierCtx{};
                barrierCtx.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                         D3D12_RESOURCE_STATE_COPY_DEST, side);
                if (barrierCtx.count > 0u) {
                    CommonCopyBarrierContext::PreSync(self->desktop.Get(), dstNative, false, &barrierCtx);
                }
                self->desktop->CopyBufferRegion(
                    dstNative, alignedDestinationBufferOffset, stagingRes.Get(), stagingOffset, totalBytes);
                barrierCtx.Restore(self->desktop.Get());
                RetainTransferResourceDedup(self->transferResources, dstNative);
                RetainTransferResourceDedup(self->transferResources, stagingRes.Get());
                const UINT64 markEnd = (totalBytes > UINT64_MAX - alignedDestinationBufferOffset)
                    ? UINT64_MAX : (alignedDestinationBufferOffset + totalBytes);
                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
                    dstNative, alignedDestinationBufferOffset, markEnd);
            }
        }
    }
}

void STDMETHODCALLTYPE VTableSetPredicationX(
    ScarlettCommandList* self, ID3D12Resource* pBuffer, UINT64 alignedBufferOffset,
    D3D12_PREDICATION_OP operation)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetPredicationX", 0xF8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            alignedBufferOffset, static_cast<UINT>(operation));
        return;
    }
    if (self->desktop) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListType(self);
    if (listType == D3D12_COMMAND_LIST_TYPE_COPY || !self->desktop) {
        return;
    }
    if (!pBuffer) {
        self->desktop->SetPredication(nullptr, 0ull, operation);
        return;
    }
    ID3D12Resource* const nativeBuf = pc_compat::ScarlettResource::Unwrap(pBuffer);
    if (nativeBuf && (alignedBufferOffset % 8ull) == 0ull &&
        (operation == D3D12_PREDICATION_OP_EQUAL_ZERO || operation == D3D12_PREDICATION_OP_NOT_EQUAL_ZERO)) {
        const D3D12_RESOURCE_DESC desc = nativeBuf->GetDesc();
        CommandListCoreSideState* const side = GetOrCreateSideState(self);
        if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            alignedBufferOffset <= desc.Width &&
            sizeof(UINT64) <= desc.Width - alignedBufferOffset &&
            CanTransitionCommonCopyResource(nativeBuf, side)) {
            RetainTransferResourceDedup(self->transferResources, nativeBuf);
            self->desktop->SetPredication(nativeBuf, alignedBufferOffset, operation);
            return;
        }
    }
    if (!ScarlettGraphicsMockEnabled()) {
        self->RecordFailure("SetPredicationX", 0xF8, _ReturnAddress(), E_INVALIDARG,
                            TraceArgValue(pBuffer), alignedBufferOffset, static_cast<UINT>(operation));
    }
}

namespace {

bool IsFloatClearCompatibleFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_A8_UNORM:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        return true;
    default:
        return false;
    }
}

bool IsUintClearCompatibleFormat(DXGI_FORMAT fmt, bool isRawBuffer) noexcept
{
    if (isRawBuffer) {
        return fmt == DXGI_FORMAT_R32_TYPELESS || fmt == DXGI_FORMAT_UNKNOWN;
    }
    if (IsFloatClearCompatibleFormat(fmt)) {
        return true;
    }
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SINT:
        return true;
    default:
        return false;
    }
}

std::atomic<UINT64> g_clearUavUintExecuted{0ull};
std::atomic<UINT64> g_clearUavFloatExecuted{0ull};
std::atomic<UINT64> g_clearUavFloatAsRawUint{0ull};
std::atomic<UINT64> g_clearUavSkipped{0ull};

} // namespace

template <bool IsFloat>
void ClearUnorderedAccessViewImpl(
    ScarlettCommandList* self,
    D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle,
    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle,
    ID3D12Resource* pResource,
    const std::conditional_t<IsFloat, FLOAT, UINT>* values,
    UINT numRects,
    const D3D12_RECT* pRects,
    const char* opName,
    UINT vtableSlot,
    void* callerAddr) noexcept
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure(opName, vtableSlot, callerAddr, DXGI_ERROR_INVALID_CALL, numRects);
        return;
    }
    if (self->desktop) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    CommandListCoreSideState* const side = GetOrCreateSideState(self);
    const D3D12_COMMAND_LIST_TYPE listType = side
        ? GetCachedListTypeFromSide(self, *side)
        : GetCachedListType(self);
    if (listType == D3D12_COMMAND_LIST_TYPE_COPY || !self->desktop || !self->descriptors) {
        return;
    }
    using ValueT = std::conditional_t<IsFloat, FLOAT, UINT>;
    std::array<ValueT, 4> clearVals{};
    if (!values || !FastSehCopyCurrentProcessMemory(clearVals.data(), values, sizeof(clearVals))) {
        if (!ScarlettGraphicsMockEnabled()) {
            self->RecordFailure(opName, vtableSlot, callerAddr, E_INVALIDARG, numRects);
        }
        return;
    }
    constexpr UINT kMaxClearRects = 4096u;
    constexpr UINT kStackClearRects = 64u;
    std::array<D3D12_RECT, kStackClearRects> stackRects{};
    std::vector<D3D12_RECT> heapRects;
    D3D12_RECT* rectPtr = nullptr;
    if (numRects > 0u) {
        if (!pRects || numRects > kMaxClearRects) {
            if (!ScarlettGraphicsMockEnabled()) {
                self->RecordFailure(opName, vtableSlot, callerAddr, E_INVALIDARG, numRects);
            }
            return;
        }
        if (numRects <= kStackClearRects) {
            rectPtr = stackRects.data();
        } else {
            try {
                heapRects.resize(numRects);
            } catch (const std::bad_alloc&) {
                self->RecordFailure(opName, vtableSlot, callerAddr, E_OUTOFMEMORY, numRects);
                return;
            }
            rectPtr = heapRects.data();
        }
        if (!FastSehCopyCurrentProcessMemory(
                rectPtr, pRects, static_cast<SIZE_T>(numRects) * sizeof(D3D12_RECT))) {
            if (!ScarlettGraphicsMockEnabled()) {
                self->RecordFailure(opName, vtableSlot, callerAddr, E_INVALIDARG, numRects);
            }
            return;
        }
        for (UINT i = 0u; i < numRects; ++i) {
            if (rectPtr[i].left > rectPtr[i].right || rectPtr[i].top > rectPtr[i].bottom) {
                if (!ScarlettGraphicsMockEnabled()) {
                    self->RecordFailure(opName, vtableSlot, callerAddr, E_INVALIDARG, numRects);
                }
                return;
            }
        }
    }

    D3D12_GPU_DESCRIPTOR_HANDLE nativeGpu{};
    ID3D12DescriptorHeap* visibleHeap = nullptr;
    D3D12_DESCRIPTOR_HEAP_TYPE heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
    const HRESULT gpuHr = self->descriptors->ResolveGpuTableForTranslated(
        gpuHandle.ptr, 1u, nativeGpu, &visibleHeap, nullptr, &heapType, &lease,
        /*requireFullSpan=*/true, /*requireCbvSnapshot=*/false);
    if (FAILED(gpuHr) || !visibleHeap || nativeGpu.ptr == 0ull ||
        heapType != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        if (!ScarlettGraphicsMockEnabled()) {
            self->RecordFailure(opName, vtableSlot, callerAddr, FAILED(gpuHr) ? gpuHr : E_INVALIDARG, numRects);
        }
        return;
    }

    pc_compat::ScarlettDescriptorBridge::UavShadowEntry shadowEntry{};
    if (lease && !lease->UavShadows().empty()) {
        shadowEntry = lease->UavShadows()[0];
    } else {
        std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry> shadowScratch;
        if (self->descriptors->CollectUavShadowsForGpuRange(nativeGpu, 1u, shadowScratch) > 0u &&
            !shadowScratch.empty()) {
            shadowEntry = shadowScratch[0];
        } else if (gpuHandle.ptr != nativeGpu.ptr &&
                   self->descriptors->CollectUavShadowsForGpuRange(gpuHandle, 1u, shadowScratch) > 0u &&
                   !shadowScratch.empty()) {
            shadowEntry = shadowScratch[0];
        }
    }

    bool isShadow = false;
    ID3D12Resource* targetRes = nullptr;
    if (shadowEntry.shadowResource) {
        if (shadowEntry.readOnly) {
            g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
        isShadow = true;
        targetRes = shadowEntry.shadowResource.Get();
        if (shadowEntry.sourceNativeResource) {
            RetainTransferResourceDedup(self->transferResources, shadowEntry.sourceNativeResource.Get());
        }
    } else {
        targetRes = pResource ? pc_compat::ScarlettResource::Unwrap(pResource) : nullptr;
    }
    if (!targetRes || IsUploadOrReadbackHeapResource(targetRes, side) ||
        !ResourceAllowsUavCached(targetRes, side)) {
        g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
        if (!ScarlettGraphicsMockEnabled()) {
            self->RecordFailure(opName, vtableSlot, callerAddr, E_INVALIDARG, numRects);
        }
        return;
    }

    const D3D12_RESOURCE_DESC targetDesc = targetRes->GetDesc();
    const bool targetIsBuffer = (targetDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    if (targetIsBuffer && numRects > 0u) {
        for (UINT i = 0u; i < numRects; ++i) {
            if (rectPtr[i].top != 0 || rectPtr[i].bottom != 1) {
                g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
                if (!ScarlettGraphicsMockEnabled()) {
                    self->RecordFailure(opName, vtableSlot, callerAddr, E_INVALIDARG, numRects);
                }
                return;
            }
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE nativeCpu{};
    if (isShadow) {
        // In shadow mode nativeGpu describes shadowEntry.shadowResource; nativeCpu must match that exact
        // shadow descriptor from the staging heap rather than cpuHandle (which may reference sourceNativeResource).
        static_cast<void>(self->descriptors->TryResolveGpuToStagingCpu(gpuHandle.ptr, 1u, nativeCpu));
        if (nativeCpu.ptr == 0ull) {
            g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
    } else {
        if (cpuHandle.ptr != 0ull) {
            static_cast<void>(self->descriptors->MaterializeHandle(
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, cpuHandle.ptr, &nativeCpu));
        }
        if (nativeCpu.ptr == 0ull) {
            D3D12_CPU_DESCRIPTOR_HANDLE gpuStagingCpu{};
            if (self->descriptors->TryResolveGpuToStagingCpu(gpuHandle.ptr, 1u, gpuStagingCpu) &&
                gpuStagingCpu.ptr != 0ull) {
                nativeCpu = gpuStagingCpu;
            }
        }
        if (nativeCpu.ptr == 0ull) {
            g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
            if (!ScarlettGraphicsMockEnabled()) {
                self->RecordFailure(opName, vtableSlot, callerAddr, E_INVALIDARG, numRects);
            }
            return;
        }
    }

    const bool isRawBufferUav =
        isShadow && targetIsBuffer &&
        (shadowEntry.shadowFormat == DXGI_FORMAT_R32_TYPELESS || shadowEntry.shadowFormat == DXGI_FORMAT_UNKNOWN);

    DXGI_FORMAT effectiveFormat = DXGI_FORMAT_UNKNOWN;
    if (isShadow && shadowEntry.shadowFormat != DXGI_FORMAT_UNKNOWN) {
        effectiveFormat = shadowEntry.shadowFormat;
    } else if (isRawBufferUav) {
        effectiveFormat = DXGI_FORMAT_R32_TYPELESS;
    } else {
        effectiveFormat = targetDesc.Format;
    }

    bool emitAsRawUintBits = false;
    if constexpr (IsFloat) {
        if (isRawBufferUav) {
            // Desktop D3D12 rejects ClearUnorderedAccessViewFloat on R32_TYPELESS RAW buffers;
            // emit ClearUnorderedAccessViewUint with the raw IEEE-754 float bit patterns instead.
            emitAsRawUintBits = true;
        } else if (effectiveFormat == DXGI_FORMAT_UNKNOWN) {
            // Unverified buffer UAV in translated mode: skip to avoid GPU fault on raw/structured views.
            if (targetIsBuffer && TranslatedOnlyModeEnabled()) {
                g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
                return;
            }
        } else if (!IsFloatClearCompatibleFormat(effectiveFormat)) {
            g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
            if (!ScarlettGraphicsMockEnabled()) {
                self->RecordFailure(opName, vtableSlot, callerAddr, E_INVALIDARG, numRects);
            }
            return;
        }
    } else {
        if (effectiveFormat != DXGI_FORMAT_UNKNOWN &&
            !IsUintClearCompatibleFormat(effectiveFormat, isRawBufferUav)) {
            g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
            if (!ScarlettGraphicsMockEnabled()) {
                self->RecordFailure(opName, vtableSlot, callerAddr, E_INVALIDARG, numRects);
            }
            return;
        }
    }

    auto emitDesktopClear = [&]() noexcept {
        if constexpr (IsFloat) {
            if (emitAsRawUintBits) {
                UINT rawBits[4]{
                    std::bit_cast<UINT>(clearVals[0]),
                    std::bit_cast<UINT>(clearVals[1]),
                    std::bit_cast<UINT>(clearVals[2]),
                    std::bit_cast<UINT>(clearVals[3])};
                self->desktop->ClearUnorderedAccessViewUint(
                    nativeGpu, nativeCpu, targetRes, rawBits, numRects, rectPtr);
                g_clearUavFloatAsRawUint.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                self->desktop->ClearUnorderedAccessViewFloat(
                    nativeGpu, nativeCpu, targetRes, clearVals.data(), numRects, rectPtr);
                g_clearUavFloatExecuted.fetch_add(1ull, std::memory_order_relaxed);
            }
        } else {
            self->desktop->ClearUnorderedAccessViewUint(
                nativeGpu, nativeCpu, targetRes, clearVals.data(), numRects, rectPtr);
            g_clearUavUintExecuted.fetch_add(1ull, std::memory_order_relaxed);
        }
    };

    try {
        const auto sameHeap = [visibleHeap](const auto& retained) { return retained.Get() == visibleHeap; };
        if (std::none_of(self->boundDescriptorHeaps.begin(), self->boundDescriptorHeaps.end(), sameHeap)) {
            self->boundDescriptorHeaps.emplace_back(visibleHeap);
            MarkListDirty(self, kDirtyDescHeaps);
        }
        if (lease) {
            if (self->dynamicTableLeasesGeneration != self->recordingGeneration) {
                self->dynamicTableLeases.clear();
                self->dynamicTableLeasesGeneration = self->recordingGeneration;
            }
            self->dynamicTableLeases.emplace_back(lease);
        }
    } catch (const std::bad_alloc&) {
        self->RecordFailure(opName, vtableSlot, callerAddr, E_OUTOFMEMORY, numRects);
        return;
    }
    RetainTransferResourceDedup(self->transferResources, targetRes);
    self->NotifyIndirectClampBarrierOrWrite(targetRes);
    if (isShadow && shadowEntry.sourceNativeResource) {
        self->NotifyIndirectClampBarrierOrWrite(shadowEntry.sourceNativeResource.Get());
    }

    bool heapAlreadyBound = false;
    for (UINT i = 0u; i < self->activeDesktopDescriptorHeapCount; ++i) {
        if (self->activeDesktopDescriptorHeaps[i] == visibleHeap) {
            heapAlreadyBound = true;
            break;
        }
    }
    std::array<ID3D12DescriptorHeap*, 2> prevHeaps{};
    UINT prevCount = 0u;
    bool tempBoundHeaps = false;
    if (!heapAlreadyBound) {
        prevCount = self->activeDesktopDescriptorHeapCount;
        for (UINT i = 0u; i < prevCount && i < 2u; ++i) {
            prevHeaps[i] = self->activeDesktopDescriptorHeaps[i];
        }
        ID3D12DescriptorHeap* samplerHeap = nullptr;
        for (UINT i = 0u; i < prevCount && i < 2u; ++i) {
            if (prevHeaps[i] && prevHeaps[i]->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
                samplerHeap = prevHeaps[i];
                break;
            }
        }
        ID3D12DescriptorHeap* tempHeaps[2]{visibleHeap, samplerHeap};
        const UINT tempCount = samplerHeap ? 2u : 1u;
        self->desktop->SetDescriptorHeaps(tempCount, tempHeaps);
        tempBoundHeaps = true;
    }

    if (side) {
        FlushPendingBarriersLocked(self, *side);
    }
    self->PushRecentOpTrace(
        6u, nullptr, IsFloat ? 1u : 0u, static_cast<UINT32>(effectiveFormat), numRects,
        gpuHandle.ptr, static_cast<UINT8>((isShadow ? 1u : 0u) | (emitAsRawUintBits ? 2u : 0u)));
    if (isShadow) {
        const bool canShadowSync = (shadowEntry.sourceNativeResource != nullptr) &&
                                   (!shadowEntry.isDepthStencil || listType != D3D12_COMMAND_LIST_TYPE_COMPUTE);
        if (canShadowSync) {
            static_cast<void>(self->descriptors->RecordUavShadowPreSync(
                self->desktop.Get(), shadowEntry, D3D12_RESOURCE_STATE_COMMON,
                targetIsBuffer ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                &self->transferResources));
        }
        if (targetIsBuffer) {
            D3D12_RESOURCE_BARRIER toUav{};
            toUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toUav.Transition = {
                targetRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            self->desktop->ResourceBarrier(1u, &toUav);
        }
        emitDesktopClear();
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        uavBarrier.UAV.pResource = targetRes;
        self->desktop->ResourceBarrier(1u, &uavBarrier);
        if (canShadowSync) {
            static_cast<void>(self->descriptors->RecordUavShadowPostSync(
                self->desktop.Get(), shadowEntry, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &self->transferResources));
        }
        if (targetIsBuffer) {
            D3D12_RESOURCE_BARRIER toCommon{};
            toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toCommon.Transition = {
                targetRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON};
            self->desktop->ResourceBarrier(1u, &toCommon);
        }
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(targetRes, 0ull, UINT64_MAX);
        if (shadowEntry.sourceNativeResource) {
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
                shadowEntry.sourceNativeResource.Get(), 0ull, UINT64_MAX);
        }
    } else {
        // In TranslatedOnlyMode, buffers rely on D3D12 implicit promotion from COMMON and
        // ExecuteCommandLists decay back to COMMON. Emitting an explicit COMMON->UAV transition
        // on a buffer already promoted earlier in this command list violates D3D12 state tracking.
        // Emit a targeted UAV barrier for ordering instead, while keeping COMMON<->UAV transitions
        // for kScarlettClearRestoreCommon textures (which cannot implicitly promote).
        const bool translatedBufferUav = TranslatedOnlyModeEnabled() && targetIsBuffer;
        const bool transitionToUav = HasClearRestoreCommonTag(targetRes, side) && !translatedBufferUav;
        if (transitionToUav) {
            D3D12_RESOURCE_BARRIER toUav{};
            toUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toUav.Transition = {
                targetRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            self->desktop->ResourceBarrier(1u, &toUav);
        } else if (translatedBufferUav) {
            D3D12_RESOURCE_BARRIER preUav{};
            preUav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            preUav.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            preUav.UAV.pResource = targetRes;
            self->desktop->ResourceBarrier(1u, &preUav);
        }
        emitDesktopClear();
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        uavBarrier.UAV.pResource = targetRes;
        if (side) {
            EnqueueNativeBarrier(self, *side, uavBarrier);
        } else {
            self->desktop->ResourceBarrier(1u, &uavBarrier);
        }
        if (transitionToUav) {
            D3D12_RESOURCE_BARRIER toCommon{};
            toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toCommon.Transition = {
                targetRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON};
            if (side) {
                EnqueueNativeBarrier(self, *side, toCommon);
            } else {
                self->desktop->ResourceBarrier(1u, &toCommon);
            }
        }
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(targetRes, 0ull, UINT64_MAX);
    }

    if (tempBoundHeaps) {
        if (prevCount > 0u) {
            self->desktop->SetDescriptorHeaps(prevCount, prevHeaps.data());
        } else {
            self->activeDesktopDescriptorHeaps = {};
            self->activeDesktopDescriptorHeaps[0] = visibleHeap;
            self->activeDesktopDescriptorHeapCount = 1u;
        }
        self->desktopGraphicsRootClobbered = true;
        self->computeRecording.InvalidateDesktopPipeline();
    }
}

void STDMETHODCALLTYPE VTableClearUnorderedAccessViewUintX(
    ScarlettCommandList* self,
    D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle,
    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle,
    ID3D12Resource* pResource,
    const UINT* values,
    UINT numRects,
    const D3D12_RECT* pRects)
{
    ClearUnorderedAccessViewImpl<false>(
        self, gpuHandle, cpuHandle, pResource, values, numRects, pRects,
        "ClearUnorderedAccessViewUintX", 0x1A8, _ReturnAddress());
    static std::atomic<UINT64> s_uavClearUintCount{0};
    UINT64 sample = 0;
    if (ShouldEmitHotDebugTrace() && ShouldSampleTrace(s_uavClearUintCount, sample) && values) {
        pc_compat::Trace("[pc_compat] ClearUnorderedAccessViewUintX 0x1A8 gpu=0x%llX cpu=0x%llX res=%p rects=%u (sample=%llu)",
                         static_cast<unsigned long long>(gpuHandle.ptr),
                         static_cast<unsigned long long>(cpuHandle.ptr),
                         pResource, numRects, static_cast<unsigned long long>(sample));
    }
}

void STDMETHODCALLTYPE VTableWaitValue32X(
    ScarlettCommandList* self,
    UINT_PTR address,
    UINT comparison,
    UINT32 referenceValue,
    UINT32 maskValue,
    UINT flags)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (!self->poolView || self->closed) {
        self->RecordFailure("WaitValue32X", 0x248, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            address, comparison, flags);
        return;
    }
    const UINT64 resolved = pc_compat::TranslateScarlettUmaAlias(static_cast<UINT64>(address));
    if (resolved != 0ull) {
        if (CommandListCoreSideState* const side = GetOrCreateSideState(self)) {
            try {
                side->recordedValueWaits.push_back(ScarlettRecordedValueWait{
                    resolved,
                    static_cast<UINT64>(referenceValue),
                    static_cast<UINT64>(maskValue),
                    comparison,
                    false});
            } catch (const std::bad_alloc&) {
                self->RecordFailure("WaitValue32X", 0x248, _ReturnAddress(), E_OUTOFMEMORY,
                                    address, comparison, flags);
                return;
            }
        }
    }
    GetTelemetryCollector().IncCompletions();
}

void STDMETHODCALLTYPE VTableClearUnorderedAccessViewFloatX(
    ScarlettCommandList* self,
    D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle,
    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle,
    ID3D12Resource* pResource,
    const FLOAT* values,
    UINT numRects,
    const D3D12_RECT* pRects)
{
    ClearUnorderedAccessViewImpl<true>(
        self, gpuHandle, cpuHandle, pResource, values, numRects, pRects,
        "ClearUnorderedAccessViewFloatX", 0x1B0, _ReturnAddress());
    static std::atomic<UINT64> s_uavClearFloatCount{0};
    UINT64 sample = 0;
    if (ShouldEmitHotDebugTrace() && ShouldSampleTrace(s_uavClearFloatCount, sample) && values) {
        pc_compat::Trace("[pc_compat] ClearUnorderedAccessViewFloatX 0x1B0 gpu=0x%llX cpu=0x%llX res=%p rects=%u (sample=%llu)",
                         static_cast<unsigned long long>(gpuHandle.ptr),
                         static_cast<unsigned long long>(cpuHandle.ptr),
                         pResource, numRects, static_cast<unsigned long long>(sample));
    }
}

void STDMETHODCALLTYPE VTableDiscardResourceX(
    ScarlettCommandList* self, ID3D12Resource* pResource, const D3D12_DISCARD_REGION*)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("DiscardResourceX", 0x1B8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            TraceArgValue(pResource));
        return;
    }
    if (self->desktop) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    // DiscardResource is a driver optimization hint that requires non-COMMON resource
    // states in Desktop D3D12 Debug Layer; safely treat as a no-op under the COMMON invariant.
}

void STDMETHODCALLTYPE VTableSetMarkerX(
    ScarlettCommandList*, UINT, const void*, UINT)
{
}

void STDMETHODCALLTYPE VTableBeginEventX(
    ScarlettCommandList*, UINT, const void*, UINT)
{
}

void STDMETHODCALLTYPE VTableEndEventX(ScarlettCommandList*)
{
}

template<UINT Slot>
HRESULT STDMETHODCALLTYPE VTablePipelineSyncX(
    ScarlettCommandList* self, UINT64 arg0, UINT64 arg1, UINT64 arg2, UINT64 arg3)
{
    (void)arg3;
    if (!self) {
        return E_POINTER;
    }
    if (FAILED(self->recordingStatus)) {
        return self->recordingStatus;
    }
    if (self->closed) {
        self->RecordFailure("PipelineSyncX", Slot, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, arg0, arg1, arg2);
        return DXGI_ERROR_INVALID_CALL;
    }
    if (self->desktop) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    FlushPendingBarriersIfAny(self);
    self->NotifyIndirectClampBarrierOrWrite(nullptr);
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListType(self);
    if (self->desktop &&
        (listType == D3D12_COMMAND_LIST_TYPE_DIRECT || listType == D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        uavBarrier.UAV.pResource = nullptr;
        if (CommandListCoreSideState* const side = GetOrCreateSideState(self)) {
            EnqueueNativeBarrier(self, *side, uavBarrier);
            FlushPendingBarriersLocked(self, *side);
        } else {
            self->desktop->ResourceBarrier(1u, &uavBarrier);
        }
    }
    GetTelemetryCollector().IncBarriers();
    return S_OK;
}

// Thin vtable thunks for barrier flushing and dirty-flag tracking (keep full binary/header compatibility).
void STDMETHODCALLTYPE VTableDrawInstancedX(
    ScarlettCommandList* self, UINT vertexCount, UINT instanceCount,
    UINT startVertex, UINT startInstance)
{
    PrepareWorkAndMarkDirty(self, kDirtyIa | kDirtyDrawOrIndirect | kDirtyTransfers);
    return ScarlettCommandList::DrawInstancedX(self, vertexCount, instanceCount, startVertex, startInstance);
}

void STDMETHODCALLTYPE VTableDrawIndexedInstancedX(
    ScarlettCommandList* self, UINT indexCount, UINT instanceCount,
    UINT startIndex, INT baseVertex, UINT startInstance)
{
    PrepareWorkAndMarkDirty(self, kDirtyIa | kDirtyDrawOrIndirect | kDirtyTransfers);
    return ScarlettCommandList::DrawIndexedInstancedX(
        self, indexCount, instanceCount, startIndex, baseVertex, startInstance);
}

void STDMETHODCALLTYPE VTableDispatchX(
    ScarlettCommandList* self, UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ)
{
    if (self && self->desktop && !self->closed) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    PrepareWorkAndMarkDirty(self, kDirtyCompute);
    ScarlettCommandList::DispatchCommon<0x70>(
        self, "DispatchX", threadGroupCountX, threadGroupCountY, threadGroupCountZ, 0u, _ReturnAddress());
}

void STDMETHODCALLTYPE VTableDispatchWithFlagsX(
    ScarlettCommandList* self, UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags)
{
    if (self && self->desktop && !self->closed) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    PrepareWorkAndMarkDirty(self, kDirtyCompute);
    ScarlettCommandList::DispatchCommon<0x280>(
        self, "DispatchWithFlagsX", threadGroupCountX, threadGroupCountY, threadGroupCountZ, flags, _ReturnAddress());
}

void STDMETHODCALLTYPE VTableSetGraphicsPipelineX(ScarlettCommandList* self, const void* titlePipeline)
{
    MarkListDirty(self, kDirtyGraphicsRec);
    return ScarlettCommandList::SetGraphicsPipelineX(self, titlePipeline);
}

bool CanStageTranslatedGraphics(const ScarlettCommandList& list) noexcept
{
    const auto& binding = list.graphicsRecording.Active();
    return
        SUCCEEDED(list.recordingStatus) && !list.closed && !list.lastPipelineWasCompute &&
        list.graphicsPipelineIdentity && binding &&
        (binding->translatedOverlay || binding->translatedPlan) && binding->titleRoot &&
        binding->titleRoot == list.lastBoundTitleRoot &&
        SUCCEEDED(pipeline_binding::detail::ValidateVtableRecording(list.stream));
}

void STDMETHODCALLTYPE VTableSetGraphicsRootSignatureX(ScarlettCommandList* self, const void* titleRoot)
{
    MarkListDirty(self, kDirtyGraphicsRec);
    const auto* previous = self->lastBoundTitleRoot;
    ScarlettCommandList::SetGraphicsRootSignatureX(self, titleRoot);
    if (previous != self->lastBoundTitleRoot) {
        self->ResetTranslatedGraphicsArguments();
    }
}

void STDMETHODCALLTYPE VTableSetGraphicsRoot32BitConstantsX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT num32BitValues,
    const void* pSrcData, UINT destOffsetIn32BitValues)
{
    MarkListDirty(self, kDirtyGraphicsRootC32);
    ScarlettCommandList::SetGraphicsRoot32BitConstantsX(
        self, rootParameterIndex, num32BitValues, pSrcData, destOffsetIn32BitValues);
    constexpr UINT maxDwords = pc_compat::scarlett_compute::StagedRootConstants::kMaxDwordsPerParam;
    static_assert(maxDwords == 64u);
    if (SUCCEEDED(self->recordingStatus) && num32BitValues && destOffsetIn32BitValues < maxDwords &&
        rootParameterIndex < self->translatedGraphicsConstantWrites.size()) {
        const UINT count = (std::min)(num32BitValues, maxDwords - destOffsetIn32BitValues);
        self->translatedGraphicsTables[rootParameterIndex] = {};
        self->translatedGraphicsRootDescriptors[rootParameterIndex] = {};
        self->translatedGraphicsConstantWrites[rootParameterIndex] |=
            (UINT64_MAX >> (maxDwords - count)) << destOffsetIn32BitValues;
    }
}

void STDMETHODCALLTYPE VTableSetGraphicsRootDescriptorTableX(
    ScarlettCommandList* self, UINT parameter, UINT64 titleHandle)
{
    if (ScarlettGraphicsMockEnabled() || !CanStageTranslatedGraphics(*self)) {
        ScarlettCommandList::SetGraphicsRootDescriptorTableX(self, parameter, titleHandle);
    }
    if (SUCCEEDED(self->recordingStatus) && !self->closed &&
        parameter < self->translatedGraphicsTables.size()) {
        self->InvalidateTranslatedGraphicsArgument(parameter);
        self->translatedGraphicsTables[parameter] = {titleHandle != 0, titleHandle};
    }
}

void STDMETHODCALLTYPE VTableSetGraphicsRootSrvX(ScarlettCommandList* self, UINT parameter, UINT64 titleVA)
{
    if (ScarlettGraphicsMockEnabled() || !CanStageTranslatedGraphics(*self)) {
        ScarlettCommandList::SetGraphicsRootSrvX(self, parameter, titleVA);
    }
    if (SUCCEEDED(self->recordingStatus) && !self->closed &&
        parameter < self->translatedGraphicsRootDescriptors.size()) {
        self->InvalidateTranslatedGraphicsArgument(parameter);
        self->translatedGraphicsRootDescriptors[parameter] =
            {titleVA != 0, D3D12_ROOT_PARAMETER_TYPE_SRV, titleVA};
    }
}

void STDMETHODCALLTYPE VTableSetGraphicsRoot32BitConstantX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT srcData, UINT destOffsetIn32BitValues)
{
    MarkListDirty(self, kDirtyGraphicsRootC32);
    const UINT32 val = static_cast<UINT32>(srcData);
    ScarlettCommandList::SetGraphicsRoot32BitConstantsX(
        self, rootParameterIndex, 1u, &val, destOffsetIn32BitValues);
    constexpr UINT maxDwords = pc_compat::scarlett_compute::StagedRootConstants::kMaxDwordsPerParam;
    if (SUCCEEDED(self->recordingStatus) && destOffsetIn32BitValues < maxDwords &&
        rootParameterIndex < self->translatedGraphicsConstantWrites.size()) {
        self->translatedGraphicsTables[rootParameterIndex] = {};
        self->translatedGraphicsRootDescriptors[rootParameterIndex] = {};
        self->translatedGraphicsConstantWrites[rootParameterIndex] |= (UINT64{1} << destOffsetIn32BitValues);
    }
}

void STDMETHODCALLTYPE VTableSetGraphicsRootCbvX(ScarlettCommandList* self, UINT parameter, UINT64 titleVA)
{
    if (SUCCEEDED(self->recordingStatus) && !self->closed &&
        parameter < self->translatedGraphicsRootDescriptors.size()) {
        self->InvalidateTranslatedGraphicsArgument(parameter);
        self->translatedGraphicsRootDescriptors[parameter] =
            {titleVA != 0, D3D12_ROOT_PARAMETER_TYPE_CBV, titleVA};
    }
    if (ScarlettGraphicsMockEnabled() || !CanStageTranslatedGraphics(*self)) {
        ScarlettCommandList::MockOrRejectRecordingX<0x150, UINT, UINT64>(self, parameter, titleVA);
    }
}

void STDMETHODCALLTYPE VTableSetGraphicsRootUavX(ScarlettCommandList* self, UINT parameter, UINT64 titleVA)
{
    if (SUCCEEDED(self->recordingStatus) && !self->closed &&
        parameter < self->translatedGraphicsRootDescriptors.size()) {
        self->InvalidateTranslatedGraphicsArgument(parameter);
        self->translatedGraphicsRootDescriptors[parameter] =
            {titleVA != 0, D3D12_ROOT_PARAMETER_TYPE_UAV, titleVA};
    }
    if (ScarlettGraphicsMockEnabled() || !CanStageTranslatedGraphics(*self)) {
        ScarlettCommandList::MockOrRejectRecordingX<0x170, UINT, UINT64>(self, parameter, titleVA);
    }
}

void STDMETHODCALLTYPE VTableDispatchMesh(
    ScarlettCommandList* self, UINT groupsX, UINT groupsY, UINT groupsZ)
{
    if (!self) {
        return;
    }
    if (ScarlettCommandList::TryDispatchTranslatedMesh(self, groupsX, groupsY, groupsZ)) {
        return;
    }
    ScarlettCommandList::MockOrRejectRecordingX<0x408>(self, groupsX, groupsY, groupsZ);
}

void STDMETHODCALLTYPE VTableDispatchMeshX(
    ScarlettCommandList* self, UINT groupsX, UINT64 flags, UINT64 indirectArgs, UINT64 payload)
{
    if (!self) {
        return;
    }
    // The translated mesh PSO path only accepts pipelines without an
    // amplification stage. Its direct dispatch uses the explicit group count.
    if (indirectArgs == 0ull &&
        ScarlettCommandList::TryDispatchTranslatedMesh(self, groupsX, 1u, 1u)) {
        return;
    }
    ScarlettCommandList::MockOrRejectRecordingX<0x320>(self, groupsX, flags, indirectArgs, payload);
}

template<UINT Slot, class... Args>
void STDMETHODCALLTYPE VTableInvalidateUntrackedGraphicsRootX(
    ScarlettCommandList* self, UINT parameter, Args... args)
{
    self->InvalidateTranslatedGraphicsArgument(parameter);
    return ScarlettCommandList::MockOrRejectRecordingX<Slot, UINT, Args...>(self, parameter, args...);
}

void STDMETHODCALLTYPE VTableSetIndexBufferX(
    ScarlettCommandList* self, const D3D12_INDEX_BUFFER_VIEW* titleView)
{
    MarkListDirty(self, kDirtyIa);
    return ScarlettCommandList::SetIndexBufferX(self, titleView);
}

void STDMETHODCALLTYPE VTableSetVertexBuffersX(
    ScarlettCommandList* self, UINT first, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views)
{
    MarkListDirty(self, kDirtyIa);
    return ScarlettCommandList::SetVertexBuffersX(self, first, count, views);
}

void STDMETHODCALLTYPE VTableSetRenderTargetsX(
    ScarlettCommandList* self, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* targets,
    BOOL contiguous, const D3D12_CPU_DESCRIPTOR_HANDLE* depth)
{
    InvalidateTranslatedGfxOmState(self);
    PrepareWorkAndMarkDirty(self, kDirtyClearAttach);
    return ScarlettCommandList::SetRenderTargetsX(self, count, targets, contiguous, depth);
}

void STDMETHODCALLTYPE VTableSetComputeRootSignatureX(ScarlettCommandList* self, const void* titleRoot)
{
    MarkListDirty(self, kDirtyCompute);
    return ScarlettCommandList::SetComputeRootSignatureX(self, titleRoot);
}

void STDMETHODCALLTYPE VTableSetComputeRootDescriptorTableX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 baseDescriptor)
{
    MarkListDirty(self, kDirtyCompute);
    return ScarlettCommandList::SetComputeRootDescriptorTableX(self, rootParameterIndex, baseDescriptor);
}

void STDMETHODCALLTYPE VTableSetComputeRoot32BitConstantX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT srcData, UINT destOffsetIn32BitValues)
{
    MarkListDirty(self, kDirtyCompute);
    return ScarlettCommandList::SetComputeRoot32BitConstantX(
        self, rootParameterIndex, srcData, destOffsetIn32BitValues);
}

void STDMETHODCALLTYPE VTableSetComputeRoot32BitConstantsX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT num32BitValues,
    const void* pSrcData, UINT destOffsetIn32BitValues)
{
    MarkListDirty(self, kDirtyCompute);
    return ScarlettCommandList::SetComputeRoot32BitConstantsX(
        self, rootParameterIndex, num32BitValues, pSrcData, destOffsetIn32BitValues);
}

void STDMETHODCALLTYPE VTableSetComputeRootCbvX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    MarkListDirty(self, kDirtyCompute);
    return ScarlettCommandList::SetComputeRootCbvX(self, rootParameterIndex, bufferLocation);
}

void STDMETHODCALLTYPE VTableSetComputeRootSrvX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    MarkListDirty(self, kDirtyCompute);
    return ScarlettCommandList::SetComputeRootSrvX(self, rootParameterIndex, bufferLocation);
}

void STDMETHODCALLTYPE VTableSetComputeRootUavX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    MarkListDirty(self, kDirtyCompute);
    return ScarlettCommandList::SetComputeRootUavX(self, rootParameterIndex, bufferLocation);
}

void STDMETHODCALLTYPE VTableExecuteIndirectX(
    ScarlettCommandList* self, void* cmdSig, UINT maxCount,
    void* argBuffer, UINT64 argOffset, void* countBuffer, UINT64 countOffset)
{
    if (!self) {
        return;
    }
    if (TranslatedOnlyModeEnabled()) {
        if (FAILED(self->recordingStatus)) {
            return;
        }
        if (self->closed) {
            self->RecordFailure("ExecuteIndirectX", 0x1E8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, maxCount);
            return;
        }
        PrepareWorkAndMarkDirty(self, kDirtyDrawOrIndirect | kDirtyTransfers);
        FlushPendingBarriersIfAny(self);
        if (self->TryRecordTranslatedExecuteIndirect(
                cmdSig, maxCount, argBuffer, argOffset, countBuffer, countOffset)) {
            return;
        }
        if (ScarlettGraphicsMockEnabled()) {
            static std::atomic<UINT64> mock1E8Count{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(mock1E8Count, sample)) {
                const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
                pc_compat::Trace("[pc_compat] Scarlett graphics mock slot=0x1E8 list=%p pso=%p rva=0x%llX "
                                 "sig=%p max=%u arg=%p+0x%llX cnt=%p+0x%llX -> 0x00000000 (sample=%llu)",
                                 self, self->graphicsPipelineIdentity, static_cast<unsigned long long>(rva),
                                 cmdSig, maxCount, argBuffer, static_cast<unsigned long long>(argOffset),
                                 countBuffer, static_cast<unsigned long long>(countOffset),
                                 static_cast<unsigned long long>(sample));
            }
            return;
        }
        pc_compat::RejectScarlettRecording<0x1E8>(
            self->recordingStatus, self, _ReturnAddress(),
            TraceArgValue(cmdSig), maxCount, TraceArgValue(argBuffer), argOffset, TraceArgValue(countBuffer));
        return;
    }
    PrepareWorkAndMarkDirty(self, kDirtyDrawOrIndirect | kDirtyTransfers);
    ScarlettCommandList::MockOrRejectRecordingX<0x1E8, void*, UINT, void*, UINT64, void*, UINT64>(
        self, cmdSig, maxCount, argBuffer, argOffset, countBuffer, countOffset);
}

struct ScarlettResourceBarrierSyncParams {
    UINT syncFlags;
    UINT controlFlags;
    UINT64 baseAddress;
    SIZE_T sizeBytes;
};

struct ScarlettResourceBarrierSummary {
    ScarlettResourceBarrierSyncParams bottomOfPipe;
    ScarlettResourceBarrierSyncParams topOfPipe;
    UINT supplemental;
};

static_assert(sizeof(ScarlettResourceBarrierSyncParams) == 24u);
static_assert(sizeof(ScarlettResourceBarrierSummary) == 56u);
static_assert(offsetof(ScarlettResourceBarrierSummary, supplemental) == 48u);

void STDMETHODCALLTYPE VTableResourceBarrierX0x460(
    ScarlettCommandList* self, UINT numBarriers, const D3D12_RESOURCE_BARRIER* barriers,
    UINT sharedFlags, ScarlettResourceBarrierSummary* summaryActions)
{
    constexpr UINT kPreventPipelineSync = 0x00010000u;
    if ((sharedFlags & ~kPreventPipelineSync) != 0u) {
        self->RecordFailure("ResourceBarrierX", 0x460, _ReturnAddress(), E_NOTIMPL, numBarriers, sharedFlags);
        return;
    }
    ScarlettCommandList::ResourceBarrierX(self, numBarriers, barriers);
    if (summaryActions) {
        // Desktop barriers record the required synchronization directly.
        *summaryActions = {};
    }
}

auto MakeScarlettCommandListVTable(bool graphicsBinding, bool computeBinding, bool nativeTransfers)
{
    // Cover through 0x600 so Scarlett ID3D12GraphicsCommandList7..10 / console extension slots
    // (such as Enhanced Barriers at +0x490) never index past the vtable into adjacent static tables.
    std::array<FARPROC, 0x600 / sizeof(FARPROC) + 1> table{};
    table[0] = std::bit_cast<FARPROC>(&ScarlettCommandList::QueryInterface);
    table[1] = std::bit_cast<FARPROC>(&ScarlettCommandList::AddRef);
    table[2] = std::bit_cast<FARPROC>(&ScarlettCommandList::Release);
    table[0x18 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandListGetPrivateData);
    table[0x20 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandListSetPrivateData);
    table[0x28 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandListSetPrivateDataInterface);
    table[0x30 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandListSetName);
    table[0x38 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandListGetDevice);
    table[0x40 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandListGetType);
    table[0x48 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::Close);
    table[0xA0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetPrimitiveTopologyX);
    table[0x100 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetDescriptorHeapsX);
    if (nativeTransfers) {
        table[0x78 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::CopyBufferRegionX);
        table[0x80 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::CopyTextureRegionX);
        table[0x88 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::CopyResourceX);
        table[0x98 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::ResolveSubresourceX);
        table[0xD0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::ResourceBarrierX);
    }
    if (computeBinding) {
        table[0x70 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableDispatchX);
        table[0x280 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableDispatchWithFlagsX);
        table[0xC8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsPipelineX);
        table[0x108 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetComputeRootSignatureX);
        table[0x118 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetComputeRootDescriptorTableX);
        table[0x128 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetComputeRoot32BitConstantX);
        table[0x130 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsRoot32BitConstantX);
        table[0x138 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetComputeRoot32BitConstantsX);
        table[0x148 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetComputeRootCbvX);
        table[0x150 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsRootCbvX);
        table[0x158 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetComputeRootSrvX);
        table[0x168 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetComputeRootUavX);
    }
    if (graphicsBinding || computeBinding) {
        table[0x1E8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableExecuteIndirectX);
        table[0x4A0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::AllocateCommandBufferMemoryX);
    }
    if (graphicsBinding || computeBinding || nativeTransfers) {
        table[0x2A8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::CopyTextureRegionFlagsX);
        table[0x2B0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::CopyResourceFlagsX);
    }
    if (graphicsBinding) {
        table[0x60 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableDrawInstancedX);
        table[0x68 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableDrawIndexedInstancedX);
        table[0xA8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetViewportsX);
        table[0xB0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetScissorRectsX);
        table[0xB8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetBlendFactorX);
        table[0xC0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetStencilRefX);
        table[0xC8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsPipelineX);
        table[0x110 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsRootSignatureX);
        table[0x120 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsRootDescriptorTableX);
        table[0x140 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsRoot32BitConstantsX);
        table[0x160 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsRootSrvX);
        table[0x170 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsRootUavX);
        table[0x178 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetIndexBufferX);
        table[0x180 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetVertexBuffersX);
        table[0x190 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetRenderTargetsX);
        table[0x1F0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::CopyMemoryToMemoryX);
        table[0x230 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetDepthBoundsX);
        table[0x258 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetGraphicsState258X);
        table[0x470 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetSampleCoverageMaskX);
    }
    table[0x198 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::ClearDepthStencilX);
    table[0x1A0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::ClearRenderTargetX);
    table[0xE0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableBeginQueryX);
    table[0xE8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableEndQueryX);
    table[0xF0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableResolveQueryDataX);
    table[0xF8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetPredicationX);
    table[0x1A8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableClearUnorderedAccessViewUintX);
    table[0x1B0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableClearUnorderedAccessViewFloatX);
    table[0x1B8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableDiscardResourceX);
    table[0x1C0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetMarkerX);
    table[0x1C8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableBeginEventX);
    table[0x1D0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableEndEventX);
    table[0x238 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::WriteFrameMarkerX);
    table[0x240 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::WriteTimestampX);
    table[0x248 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableWaitValue32X);
    table[0x250 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::WriteCompletionX);
    table[0x328 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(
        &ScarlettCommandList::MockOrRejectRecordingX<0x328, UINT, UINT>);
    table[0x3F0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetShadingRateX);
    table[0x320 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableDispatchMeshX);
    table[0x408 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableDispatchMesh);
    table[0x418 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTablePipelineSyncX<0x418>);
    table[0x420 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTablePipelineSyncX<0x420>);
    table[0x458 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableResetX);
    table[0x460 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableResourceBarrierX0x460);
    table[0x490 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::BarrierX);
    FillNullVtableSlots<ScarlettCommandList>(table);
    return table;
}

const auto kScarlettCommandListVTable = MakeScarlettCommandListVTable(false, false, false);
const auto kScarlettGraphicsBindingListVTable = MakeScarlettCommandListVTable(true, true, false);
const auto kScarlettComputeBindingListVTable = MakeScarlettCommandListVTable(false, true, false);
const auto kScarlettTransferListVTable = MakeScarlettCommandListVTable(false, false, true);
const auto kScarlettGraphicsBindingTransferListVTable = MakeScarlettCommandListVTable(true, true, true);
const auto kScarlettComputeBindingTransferListVTable = MakeScarlettCommandListVTable(false, true, true);

} // namespace

const FARPROC* GetScarlettCommandListVTable(bool graphicsBinding, bool computeBinding, bool nativeTransfers) noexcept
{
    return graphicsBinding
        ? (nativeTransfers ? kScarlettGraphicsBindingTransferListVTable.data()
                           : kScarlettGraphicsBindingListVTable.data())
        : (computeBinding
            ? (nativeTransfers ? kScarlettComputeBindingTransferListVTable.data()
                               : kScarlettComputeBindingListVTable.data())
            : (nativeTransfers ? kScarlettTransferListVTable.data()
                               : kScarlettCommandListVTable.data()));
}

bool IsScarlettCommandListVTable(const void* vtable) noexcept
{
    return vtable == kScarlettCommandListVTable.data() ||
        vtable == kScarlettGraphicsBindingListVTable.data() ||
        vtable == kScarlettComputeBindingListVTable.data() ||
        vtable == kScarlettTransferListVTable.data() ||
        vtable == kScarlettGraphicsBindingTransferListVTable.data() ||
        vtable == kScarlettComputeBindingTransferListVTable.data();
}

bool ScarlettCommandList::TryDispatchTranslatedMesh(
    ScarlettCommandList* self, UINT groupsX, UINT groupsY, UINT groupsZ) noexcept
{
    if (!self || !self->desktop || self->closed || FAILED(self->recordingStatus)) {
        return false;
    }
    PrepareWorkAndMarkDirty(self, kDirtyDrawOrIndirect | kDirtyTransfers);
    return self->TryRecordTranslatedGraphics(
        {TranslatedGraphicsOperation::DispatchMesh, groupsX, groupsY, groupsZ});
}

bool CmdListHasRecordedValueWaits(const ScarlettCommandList* list) noexcept
{
    if (!list) {
        return false;
    }
    const CommandListCoreSideState* const side = FindSideState(list);
    return side != nullptr && !side->recordedValueWaits.empty();
}

void CopyCmdListRecordedValueWaits(
    const ScarlettCommandList* list, std::vector<ScarlettRecordedValueWait>& out) noexcept
{
    if (!list) {
        return;
    }
    const CommandListCoreSideState* const side = FindSideState(list);
    if (!side || side->recordedValueWaits.empty()) {
        return;
    }
    try {
        out.insert(out.end(), side->recordedValueWaits.begin(), side->recordedValueWaits.end());
    } catch (...) {
    }
}

void CopyCmdListRecordedValueWrites(
    const ScarlettCommandList* list, std::vector<ScarlettRecordedValueWrite>& out) noexcept
{
    if (!list) {
        return;
    }
    const CommandListCoreSideState* const side = FindSideState(list);
    if (!side || side->recordedValueWrites.empty()) {
        return;
    }
    try {
        out.insert(out.end(), side->recordedValueWrites.begin(), side->recordedValueWrites.end());
    } catch (...) {
    }
}

void GetClearUavTelemetrySnapshot(
    UINT64& outUint, UINT64& outFloat, UINT64& outFloatRaw, UINT64& outSkipped) noexcept
{
    outUint = g_clearUavUintExecuted.load(std::memory_order_relaxed);
    outFloat = g_clearUavFloatExecuted.load(std::memory_order_relaxed);
    outFloatRaw = g_clearUavFloatAsRawUint.load(std::memory_order_relaxed);
    outSkipped = g_clearUavSkipped.load(std::memory_order_relaxed);
}

} // namespace pc_compat::d3d12_internal
