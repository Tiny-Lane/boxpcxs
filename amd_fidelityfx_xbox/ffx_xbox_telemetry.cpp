#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>

#include "ffx_xbox_control.h"
#include "ffx_xbox_game_hook.h"
#include "ffx_xbox_runtime.h"
#include "ffx_xbox_telemetry.h"

namespace pc_compat::ffx_xbox {

TelemetryCounters g_telemetry{};

namespace {

struct TelemetryProviderSnapshot {
    std::mutex writeMutex;
    std::atomic<uint32_t> seq{0};
    char provider[128] = "none";
    char dllPath[512] = "none";
};

TelemetryProviderSnapshot g_providerSnapshot{};

struct TelemetryFileState {
    std::atomic<uint32_t> initState{0}; // 0=uninitialized, 1=initializing, 2=initialized
    std::atomic<bool> hasPath{false};
    wchar_t targetPath[1024]{};
    wchar_t tmpPath[1040]{};
    std::atomic<uint64_t> lastFlushTickMs{0};
    std::atomic<uint64_t> lastFlushDispatchCount{0};
    std::atomic<uint64_t> flushCount{0};
    std::atomic<bool> firstQueryFlushed{false};
    std::atomic<bool> firstDispatchFlushed{false};
    std::atomic<bool> flushing{false};
};

TelemetryFileState g_telFile{};

} // namespace

void RecordTelemetryError(ffxReturnCode_t code, const char* stage) noexcept
{
    if (code != FFX_API_RETURN_OK) {
        g_telemetry.lastError.store(static_cast<uint32_t>(code), std::memory_order_relaxed);
        g_telemetry.lastFailStage.store((stage && stage[0] != '\0') ? stage : "unknown", std::memory_order_relaxed);
    }
}

void UpdateProviderSnapshot(const char* providerName, const std::wstring& loadedDllPath) noexcept
{
    char provBuf[128]{};
    if (providerName && providerName[0] != '\0') {
        size_t outIdx = 0u;
        for (size_t i = 0u; providerName[i] != '\0' && outIdx + 1u < sizeof(provBuf); ++i) {
            const char c = providerName[i];
            provBuf[outIdx++] = (c == ' ' || c == '\t' || c == '\r' || c == '\n') ? '_' : c;
        }
        provBuf[outIdx] = '\0';
    } else {
        std::memcpy(provBuf, "none", 5u);
    }

    char dllBuf[512]{};
    bool convertedDll = false;
    if (!loadedDllPath.empty()) {
        const int n = ::WideCharToMultiByte(
            CP_UTF8, 0u,
            loadedDllPath.c_str(), static_cast<int>(loadedDllPath.size()),
            dllBuf, static_cast<int>(sizeof(dllBuf) - 1u),
            nullptr, nullptr);
        if (n > 0 && static_cast<size_t>(n) < sizeof(dllBuf)) {
            dllBuf[n] = '\0';
            for (int i = 0; i < n; ++i) {
                if (dllBuf[i] == '\r' || dllBuf[i] == '\n') {
                    dllBuf[i] = ' ';
                }
            }
            convertedDll = true;
        }
    }
    if (!convertedDll) {
        std::memcpy(dllBuf, "none", 5u);
    }

    std::lock_guard<std::mutex> lock(g_providerSnapshot.writeMutex);
    g_providerSnapshot.seq.fetch_add(1u, std::memory_order_release);
    std::memcpy(g_providerSnapshot.provider, provBuf, sizeof(g_providerSnapshot.provider));
    std::memcpy(g_providerSnapshot.dllPath, dllBuf, sizeof(g_providerSnapshot.dllPath));
    std::atomic_thread_fence(std::memory_order_release);
    g_providerSnapshot.seq.fetch_add(1u, std::memory_order_release);
}

void ReadProviderSnapshot(char (&outProvider)[128], char (&outDll)[512]) noexcept
{
    for (int attempt = 0; attempt < 8; ++attempt) {
        const uint32_t s1 = g_providerSnapshot.seq.load(std::memory_order_acquire);
        if ((s1 & 1u) != 0u) {
            ::SwitchToThread();
            continue;
        }
        std::memcpy(outProvider, g_providerSnapshot.provider, sizeof(outProvider));
        std::memcpy(outDll, g_providerSnapshot.dllPath, sizeof(outDll));
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint32_t s2 = g_providerSnapshot.seq.load(std::memory_order_relaxed);
        if (s1 == s2) {
            outProvider[sizeof(outProvider) - 1u] = '\0';
            outDll[sizeof(outDll) - 1u] = '\0';
            if (outProvider[0] == '\0') {
                std::memcpy(outProvider, "none", 5u);
            }
            if (outDll[0] == '\0') {
                std::memcpy(outDll, "none", 5u);
            }
            return;
        }
    }
    std::memcpy(outProvider, "none", 5u);
    std::memcpy(outDll, "none", 5u);
}

namespace {

void EnsureTelemetryFilePathInitialized() noexcept
{
    if (g_telFile.initState.load(std::memory_order_acquire) == 2u) {
        return;
    }
    uint32_t expected = 0u;
    if (!g_telFile.initState.compare_exchange_strong(
            expected, 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
        while (g_telFile.initState.load(std::memory_order_acquire) == 1u) {
            ::SwitchToThread();
        }
        return;
    }

    wchar_t envBuf[960]{};
    const DWORD len = ::GetEnvironmentVariableW(
        L"PC_COMPAT_TELEMETRY_FILE",
        envBuf,
        static_cast<DWORD>(ARRAYSIZE(envBuf)));
    if (len > 0u && len < ARRAYSIZE(envBuf)) {
        envBuf[len] = L'\0';

        size_t dirLen = 0u;
        for (size_t i = len; i > 0u; --i) {
            const wchar_t ch = envBuf[i - 1u];
            if (ch == L'\\' || ch == L'/') {
                dirLen = i;
                break;
            }
        }

        constexpr wchar_t kSiblingName[] = L"telemetry_ffx_xbox.txt";
        constexpr size_t kSiblingLen = ARRAYSIZE(kSiblingName) - 1u;
        constexpr wchar_t kTmpSuffix[] = L".tmp";
        constexpr size_t kTmpSuffixLen = ARRAYSIZE(kTmpSuffix) - 1u;

        if (dirLen + kSiblingLen + 1u <= ARRAYSIZE(g_telFile.targetPath) &&
            dirLen + kSiblingLen + kTmpSuffixLen + 1u <= ARRAYSIZE(g_telFile.tmpPath)) {
            if (dirLen > 0u) {
                std::memcpy(g_telFile.targetPath, envBuf, dirLen * sizeof(wchar_t));
            }
            std::memcpy(g_telFile.targetPath + dirLen, kSiblingName, (kSiblingLen + 1u) * sizeof(wchar_t));

            const size_t targetLen = dirLen + kSiblingLen;
            std::memcpy(g_telFile.tmpPath, g_telFile.targetPath, targetLen * sizeof(wchar_t));
            std::memcpy(g_telFile.tmpPath + targetLen, kTmpSuffix, (kTmpSuffixLen + 1u) * sizeof(wchar_t));
            g_telFile.hasPath.store(true, std::memory_order_release);
        }
    }

    g_telFile.initState.store(2u, std::memory_order_release);
}

bool WriteTelemetryBuffer(
    const wchar_t* path,
    const char* data,
    DWORD byteLen,
    DWORD shareMode,
    DWORD creationDisposition = CREATE_ALWAYS) noexcept
{
    HANDLE h = ::CreateFileW(
        path,
        GENERIC_WRITE,
        shareMode,
        nullptr,
        creationDisposition,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0u;
    const BOOL ok = ::WriteFile(h, data, byteLen, &written, nullptr);
    ::CloseHandle(h);
    return ok != FALSE && written == byteLen;
}

int FormatTelemetryLine(char* line, size_t lineSize) noexcept
{
    char providerBuf[128]{};
    char dllBuf[512]{};
    ReadProviderSnapshot(providerBuf, dllBuf);
    const char* failStage = g_telemetry.lastFailStage.load(std::memory_order_relaxed);
    if (!failStage || failStage[0] == '\0') {
        failStage = "none";
    }
    const FsrRuntimeConfigSnapshot cfg = GetFsrRuntimeConfigSnapshot();

    const float lastPreExp = std::bit_cast<float>(g_telemetry.lastPreExposureBits.load(std::memory_order_relaxed));
    const float lastNear = std::bit_cast<float>(g_telemetry.lastCameraNearBits.load(std::memory_order_relaxed));
    const float lastFar = std::bit_cast<float>(g_telemetry.lastCameraFarBits.load(std::memory_order_relaxed));
    const float lastMvScaleX = std::bit_cast<float>(g_telemetry.lastMvScaleXBits.load(std::memory_order_relaxed));
    const float lastMvScaleY = std::bit_cast<float>(g_telemetry.lastMvScaleYBits.load(std::memory_order_relaxed));
    const float lastJitterX = std::bit_cast<float>(g_telemetry.lastJitterXBits.load(std::memory_order_relaxed));
    const float lastJitterY = std::bit_cast<float>(g_telemetry.lastJitterYBits.load(std::memory_order_relaxed));
    const float lastDtMs = std::bit_cast<float>(g_telemetry.lastFrameTimeDeltaBits.load(std::memory_order_relaxed));
    const float lastFov = std::bit_cast<float>(g_telemetry.lastCameraFovBits.load(std::memory_order_relaxed));
    const float lastSharp = std::bit_cast<float>(g_telemetry.lastSharpnessBits.load(std::memory_order_relaxed));
    auto formatPlane = [](float v, char (&buf)[32]) noexcept -> const char* {
        if (v >= 1e30f) {
            std::snprintf(buf, sizeof(buf), "fltmax");
            return buf;
        }
        std::snprintf(buf, sizeof(buf), "%.3f", v);
        return buf;
    };
    char nearBuf[32]{};
    char farBuf[32]{};

    return std::snprintf(
        line, lineSize,
        "[pc_compat][fsr_xbox_telemetry] "
        "attached=%u "
        "create_sdk_ok=%llu create_fb_ok=%llu create_fail=%llu destroy_ok=%llu "
        "query_ok=%llu configure_ok=%llu "
        "dispatch_sdk_ok=%llu dispatch_fb_ok=%llu dispatch_react_ok=%llu dispatch_fail=%llu "
        "last_error=0x%X last_fail_stage=%s "
        "render=%ux%u display=%ux%u depth_fmt=%u has_depth=%u has_mv=%u used_scratch=%u "
        "provider=%s dll=%s "
        "dispatch_bypass_ok=%llu game_hook=%u mode=%s quality=%s rt_pool_hook=%u rt_pool_mb=%u "
        "create_flags=0x%X raw_create_flags=0x%X disp_flags=0x%X color_fmt=%u out_fmt=%u mv_fmt=%u "
        "color_dim=%ux%u out_dim=%ux%u depth_dim=%ux%u mv_dim=%ux%u "
        "force_common=%u src_states=0x%X/0x%X/0x%X/0x%X "
        "has_exp=%u has_react=%u has_tc=%u reset=%u resets=%llu pre_exp=%.3f near=%s far=%s "
        "mv_scale=%.2fx%.2f jitter=%.3f,%.3f dt_ms=%.2f fov=%.3f sharp=%u:%.2f "
        "sdk_err=%llu sdk_warn=%llu flushes=%llu\n",
        static_cast<unsigned>(g_telemetry.attached.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.createSdkOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.createFallbackOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.createFail.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.destroyOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.queryOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.configureOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.dispatchSdkOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.dispatchFallbackOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.dispatchReactiveOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.dispatchFail.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastError.load(std::memory_order_relaxed)),
        failStage,
        static_cast<unsigned>(g_telemetry.lastRenderW.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastRenderH.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastDisplayW.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastDisplayH.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastDepthFmt.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.hasDepth.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.hasMv.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.usedScratchCopy.load(std::memory_order_relaxed)),
        providerBuf,
        dllBuf,
        static_cast<unsigned long long>(g_telemetry.dispatchBypassOk.load(std::memory_order_relaxed)),
        static_cast<unsigned>(IsGameFsrSelectionHookInstalled() ? 1u : 0u),
        FsrControlModeName(cfg.mode),
        FsrQualityPresetName(cfg.quality),
        static_cast<unsigned>(cfg.rtPoolHookInstalled ? 1u : 0u),
        static_cast<unsigned>(cfg.rtPoolPages / 16u),
        static_cast<unsigned>(g_telemetry.lastCreateFlags.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastRawCreateFlags.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastDispatchFlags.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastColorFmt.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastOutputFmt.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastMvFmt.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastColorResW.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastColorResH.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastOutResW.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastOutResH.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastDepthResW.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastDepthResH.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastMvResW.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastMvResH.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastForceCommon.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastSrcColorState.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastSrcDepthState.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastSrcMvState.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastSrcOutState.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.hasExposure.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.hasReactive.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.hasTc.load(std::memory_order_relaxed)),
        static_cast<unsigned>(g_telemetry.lastResetFlag.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.resetCount.load(std::memory_order_relaxed)),
        static_cast<double>(lastPreExp),
        formatPlane(lastNear, nearBuf),
        formatPlane(lastFar, farBuf),
        static_cast<double>(lastMvScaleX),
        static_cast<double>(lastMvScaleY),
        static_cast<double>(lastJitterX),
        static_cast<double>(lastJitterY),
        static_cast<double>(lastDtMs),
        static_cast<double>(lastFov),
        static_cast<unsigned>(g_telemetry.lastEnableSharpening.load(std::memory_order_relaxed)),
        static_cast<double>(lastSharp),
        static_cast<unsigned long long>(g_telemetry.sdkErrorMsgs.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.sdkWarnMsgs.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telFile.flushCount.load(std::memory_order_relaxed)));
}

} // namespace

void WriteAttachTelemetryOnce() noexcept
{
    // Pure Win32 kernel32/kernelbase path (zero LoadLibrary, zero heap allocs, zero std::mutex).
    // Uses CREATE_NEW so a companion DLL attaching later never clobbers live dispatch telemetry.
    EnsureTelemetryFilePathInitialized();
    if (!g_telFile.hasPath.load(std::memory_order_acquire)) {
        return;
    }
    char line[2048]{};
    const int n = FormatTelemetryLine(line, sizeof(line));
    if (n > 0) {
        const DWORD byteLen = static_cast<DWORD>(std::min<size_t>(static_cast<size_t>(n), sizeof(line) - 1u));
        (void)WriteTelemetryBuffer(
            g_telFile.targetPath, line, byteLen, FILE_SHARE_READ | FILE_SHARE_WRITE, CREATE_NEW);
    }
}

void MaybeFlushTelemetryFile(bool force) noexcept
{
    EnsureTelemetryFilePathInitialized();
    if (!g_telFile.hasPath.load(std::memory_order_relaxed)) {
        return;
    }

    const uint64_t totalDispatches =
        g_telemetry.dispatchSdkOk.load(std::memory_order_relaxed) +
        g_telemetry.dispatchFallbackOk.load(std::memory_order_relaxed) +
        g_telemetry.dispatchBypassOk.load(std::memory_order_relaxed) +
        g_telemetry.dispatchReactiveOk.load(std::memory_order_relaxed) +
        g_telemetry.dispatchFail.load(std::memory_order_relaxed);
    const uint64_t nowTick = ::GetTickCount64();

    if (!force) {
        const uint64_t prevTick = g_telFile.lastFlushTickMs.load(std::memory_order_relaxed);
        const uint64_t prevDisp = g_telFile.lastFlushDispatchCount.load(std::memory_order_relaxed);
        const uint64_t elapsedMs = (prevTick != 0u && nowTick >= prevTick) ? (nowTick - prevTick) : 0ull;
        const uint64_t dispDelta = (totalDispatches >= prevDisp) ? (totalDispatches - prevDisp) : 0ull;
        if (prevTick != 0u && elapsedMs < 2000ull && dispDelta < 120ull) {
            return;
        }
        if (g_telFile.flushing.exchange(true, std::memory_order_acquire)) {
            return;
        }
        // Re-check under the flush slot so concurrent callers do not double-flush.
        const uint64_t latestTick = g_telFile.lastFlushTickMs.load(std::memory_order_relaxed);
        const uint64_t latestDisp = g_telFile.lastFlushDispatchCount.load(std::memory_order_relaxed);
        const uint64_t latestElapsedMs = (latestTick != 0u && nowTick >= latestTick) ? (nowTick - latestTick) : 0ull;
        const uint64_t latestDispDelta = (totalDispatches >= latestDisp) ? (totalDispatches - latestDisp) : 0ull;
        if (latestTick != 0u && latestElapsedMs < 2000ull && latestDispDelta < 120ull) {
            g_telFile.flushing.store(false, std::memory_order_release);
            return;
        }
    } else {
        bool acquired = false;
        for (int spin = 0; spin < 64; ++spin) {
            if (!g_telFile.flushing.exchange(true, std::memory_order_acquire)) {
                acquired = true;
                break;
            }
            ::Sleep(0);
        }
        if (!acquired) {
            return;
        }
    }

    g_telFile.lastFlushTickMs.store(nowTick, std::memory_order_relaxed);
    g_telFile.lastFlushDispatchCount.store(totalDispatches, std::memory_order_relaxed);
    g_telFile.flushCount.fetch_add(1u, std::memory_order_relaxed);

    char line[2048]{};
    const int n = FormatTelemetryLine(line, sizeof(line));

    if (n > 0) {
        const DWORD byteLen = static_cast<DWORD>(std::min<size_t>(static_cast<size_t>(n), sizeof(line) - 1u));
        bool moved = false;
        if (WriteTelemetryBuffer(g_telFile.tmpPath, line, byteLen, FILE_SHARE_READ)) {
            moved = (::MoveFileExW(g_telFile.tmpPath, g_telFile.targetPath, MOVEFILE_REPLACE_EXISTING) != FALSE);
        }
        if (!moved) {
            (void)WriteTelemetryBuffer(g_telFile.targetPath, line, byteLen, FILE_SHARE_READ | FILE_SHARE_WRITE);
            ::DeleteFileW(g_telFile.tmpPath);
        }
    }

    g_telFile.flushing.store(false, std::memory_order_release);
}

void FlushAfterDispatch(bool forceNow) noexcept
{
    const bool isFirst = !g_telFile.firstDispatchFlushed.exchange(true, std::memory_order_acq_rel);
    MaybeFlushTelemetryFile(isFirst || forceNow);
}

void FlushAfterQuery() noexcept
{
    const bool isFirst = !g_telFile.firstQueryFlushed.exchange(true, std::memory_order_acq_rel);
    MaybeFlushTelemetryFile(isFirst);
}

bool ParseEnvBool(const wchar_t* name, bool defaultValue) noexcept
{
    wchar_t buf[64]{};
    const DWORD len = ::GetEnvironmentVariableW(name, buf, static_cast<DWORD>(ARRAYSIZE(buf)));
    if (len == 0u || len >= ARRAYSIZE(buf)) {
        return defaultValue;
    }
    buf[len] = L'\0';
    if (_wcsicmp(buf, L"0") == 0 || _wcsicmp(buf, L"false") == 0 ||
        _wcsicmp(buf, L"off") == 0 || _wcsicmp(buf, L"no") == 0) {
        return false;
    }
    if (_wcsicmp(buf, L"1") == 0 || _wcsicmp(buf, L"true") == 0 ||
        _wcsicmp(buf, L"on") == 0 || _wcsicmp(buf, L"yes") == 0) {
        return true;
    }
    return defaultValue;
}

namespace {

bool IsTraceEnabled() noexcept
{
    static const bool kEnabled =
        ParseEnvBool(L"PC_COMPAT_FSR_XBOX_TRACE", false) ||
        ParseEnvBool(L"PC_COMPAT_TRACE", false);
    return kEnabled;
}

} // namespace

void TracePrintf(const char* fmt, ...) noexcept
{
    if (!IsTraceEnabled() || !fmt) {
        return;
    }
    char buf[512]{};
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    ::OutputDebugStringA(buf);
}

void ShimFfxMessageCallback(uint32_t type, const wchar_t* message)
{
    if (!message || message[0] == L'\0') {
        return;
    }
    bool emitUnconditionalError = false;
    if (type == FFX_API_MESSAGE_TYPE_ERROR) {
        const uint64_t n = g_telemetry.sdkErrorMsgs.fetch_add(1u, std::memory_order_relaxed);
        emitUnconditionalError = (n < 16u);
    } else {
        g_telemetry.sdkWarnMsgs.fetch_add(1u, std::memory_order_relaxed);
    }
    if (!IsTraceEnabled() && !emitUnconditionalError) {
        return;
    }
    char buf[512]{};
    const char* level = (type == FFX_API_MESSAGE_TYPE_ERROR) ? "ERROR" : "WARN";
    std::snprintf(buf, sizeof(buf), "[pc_compat][ffx_xbox][PC_SDK %s] %ls\n", level, message);
    ::OutputDebugStringA(buf);
}

void LogShimTelemetrySummary(const char* reason) noexcept
{
    MaybeFlushTelemetryFile(true);
    if (!IsTraceEnabled()) {
        return;
    }
    TracePrintf(
        "[pc_compat][ffx_xbox] summary(%s): createSdk=%llu createFb=%llu createFail=%llu destroy=%llu "
        "query=%llu cfg=%llu dispSdk=%llu dispFb=%llu dispReact=%llu dispFail=%llu "
        "unwrap(dev=%llu,cl=%llu,res=%llu) scratchCopy=%llu strippedXbox=%llu\n",
        reason ? reason : "detach",
        static_cast<unsigned long long>(g_telemetry.createSdkOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.createFallbackOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.createFail.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.destroyOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.queryOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.configureOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.dispatchSdkOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.dispatchFallbackOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.dispatchReactiveOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.dispatchFail.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.unwrappedDevices.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.unwrappedCmdLists.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.unwrappedResources.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.scratchOutputCopies.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_telemetry.strippedXboxDescs.load(std::memory_order_relaxed)));
}

} // namespace pc_compat::ffx_xbox
