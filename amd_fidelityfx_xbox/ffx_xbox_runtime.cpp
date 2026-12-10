#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "../common/scarlett_native_unwrap.h"
#include "../common/win32_module_pinning.h"
#include "ffx_xbox_runtime.h"
#include "ffx_xbox_control.h"
#include "ffx_xbox_game_hook.h"

#pragma warning(push)
#pragma warning(disable : 4100 4201 4324 4458)
#include "../third_party/fidelityfx/include/ffx_api/ffx_api_loader.h"
#pragma warning(pop)

namespace pc_compat::ffx_xbox {

namespace {

using Microsoft::WRL::ComPtr;

constexpr const wchar_t* kPcFfxDx12DllName = L"amd_fidelityfx_dx12.dll";
constexpr uint64_t kFallbackProviderVersionId = 0x000300010004FF00ull;
constexpr const char* kFallbackProviderVersionName = "3.1.4-xbox-shim-fallback";
constexpr uint32_t kMaxChainNodes = 64u;
constexpr UINT kFallbackDescriptorPairs = 64u;

// ---------------------------------------------------------------------------
// Lock-Free Telemetry Counters & Compact Optional Trace Logging
// ---------------------------------------------------------------------------

struct TelemetryCounters {
    std::atomic<uint32_t> attached{0};
    std::atomic<uint64_t> createSdkOk{0};
    std::atomic<uint64_t> createFallbackOk{0};
    std::atomic<uint64_t> createFail{0};
    std::atomic<uint64_t> destroyOk{0};
    std::atomic<uint64_t> queryOk{0};
    std::atomic<uint64_t> configureOk{0};
    std::atomic<uint64_t> dispatchSdkOk{0};
    std::atomic<uint64_t> dispatchFallbackOk{0};
    std::atomic<uint64_t> dispatchBypassOk{0};
    std::atomic<uint64_t> dispatchReactiveOk{0};
    std::atomic<uint64_t> dispatchFail{0};
    std::atomic<uint64_t> unwrappedDevices{0};
    std::atomic<uint64_t> unwrappedCmdLists{0};
    std::atomic<uint64_t> unwrappedResources{0};
    std::atomic<uint64_t> scratchOutputCopies{0};
    std::atomic<uint64_t> strippedXboxDescs{0};
    std::atomic<uint32_t> lastError{0};
    std::atomic<const char*> lastFailStage{"none"};
    std::atomic<uint32_t> lastRenderW{0};
    std::atomic<uint32_t> lastRenderH{0};
    std::atomic<uint32_t> lastDisplayW{0};
    std::atomic<uint32_t> lastDisplayH{0};
    std::atomic<uint32_t> lastDepthFmt{0};
    std::atomic<uint32_t> hasDepth{0};
    std::atomic<uint32_t> hasMv{0};
    std::atomic<uint32_t> usedScratchCopy{0};
    std::atomic<uint32_t> lastCreateFlags{0};
    std::atomic<uint32_t> lastRawCreateFlags{0};
    std::atomic<uint32_t> lastDispatchFlags{0};
    std::atomic<uint32_t> lastColorFmt{0};
    std::atomic<uint32_t> lastOutputFmt{0};
    std::atomic<uint32_t> lastMvFmt{0};
    std::atomic<uint32_t> lastColorResW{0};
    std::atomic<uint32_t> lastColorResH{0};
    std::atomic<uint32_t> lastOutResW{0};
    std::atomic<uint32_t> lastOutResH{0};
    std::atomic<uint32_t> lastDepthResW{0};
    std::atomic<uint32_t> lastDepthResH{0};
    std::atomic<uint32_t> lastMvResW{0};
    std::atomic<uint32_t> lastMvResH{0};
    std::atomic<uint32_t> lastSrcColorState{0};
    std::atomic<uint32_t> lastSrcDepthState{0};
    std::atomic<uint32_t> lastSrcMvState{0};
    std::atomic<uint32_t> lastSrcOutState{0};
    std::atomic<uint32_t> lastForceCommon{0};
    std::atomic<uint32_t> hasExposure{0};
    std::atomic<uint32_t> hasReactive{0};
    std::atomic<uint32_t> hasTc{0};
    std::atomic<uint32_t> lastResetFlag{0};
    std::atomic<uint64_t> resetCount{0};
    std::atomic<uint32_t> lastPreExposureBits{0};
    std::atomic<uint32_t> lastCameraNearBits{0};
    std::atomic<uint32_t> lastCameraFarBits{0};
    std::atomic<uint32_t> lastMvScaleXBits{0};
    std::atomic<uint32_t> lastMvScaleYBits{0};
    std::atomic<uint32_t> lastJitterXBits{0};
    std::atomic<uint32_t> lastJitterYBits{0};
    std::atomic<uint32_t> lastFrameTimeDeltaBits{0};
    std::atomic<uint32_t> lastCameraFovBits{0};
    std::atomic<uint32_t> lastEnableSharpening{0};
    std::atomic<uint32_t> lastSharpnessBits{0};
    std::atomic<uint64_t> sdkErrorMsgs{0};
    std::atomic<uint64_t> sdkWarnMsgs{0};
};

TelemetryCounters g_telemetry{};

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

void FlushAfterDispatch(bool forceNow = false) noexcept
{
    const bool isFirst = !g_telFile.firstDispatchFlushed.exchange(true, std::memory_order_acq_rel);
    MaybeFlushTelemetryFile(isFirst || forceNow);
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

bool IsTraceEnabled() noexcept
{
    static const bool kEnabled =
        ParseEnvBool(L"PC_COMPAT_FSR_XBOX_TRACE", false) ||
        ParseEnvBool(L"PC_COMPAT_TRACE", false);
    return kEnabled;
}

bool IsFfxDebugCheckEnabled() noexcept
{
    static const bool kEnabled = ParseEnvBool(L"PC_COMPAT_FFX_DEBUG_CHECK", false);
    return kEnabled;
}

bool IsFfxDisableAutoExposureEnabled() noexcept
{
    static const bool kEnabled = ParseEnvBool(L"PC_COMPAT_FFX_DISABLE_AUTO_EXPOSURE", false);
    return kEnabled;
}

bool IsForceFallbackEnabled() noexcept
{
    InitializeFsrControlConfig();
    return GetFsrRuntimeConfigSnapshot().forceFallback;
}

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

// ---------------------------------------------------------------------------
// Dynamic System32 Loaders (ZERO static imports on d3d12.dll / d3dcompiler_47.dll)
// ---------------------------------------------------------------------------

struct SystemD3DProcs {
    HRESULT status = E_FAIL;
    decltype(&D3DCompile) compile = nullptr;
    PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serializeRootSig = nullptr;
};

const SystemD3DProcs& GetSystemD3DProcs() noexcept
{
    static const SystemD3DProcs kProcs = []() noexcept -> SystemD3DProcs {
        SystemD3DProcs procs{};
        HMODULE compilerMod = nullptr;
        constexpr wchar_t kCompilerSuffix[] = L"\\d3dcompiler_47.dll";
        if (FAILED(pc_compat::LoadPinnedSystem32Module(kCompilerSuffix, ARRAYSIZE(kCompilerSuffix), compilerMod))) {
            return procs;
        }
        HMODULE d3d12Mod = nullptr;
        constexpr wchar_t kD3d12Suffix[] = L"\\d3d12.dll";
        if (FAILED(pc_compat::LoadPinnedSystem32Module(kD3d12Suffix, ARRAYSIZE(kD3d12Suffix), d3d12Mod))) {
            return procs;
        }
        procs.compile = std::bit_cast<decltype(&D3DCompile)>(::GetProcAddress(compilerMod, "D3DCompile"));
        procs.serializeRootSig = std::bit_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
            ::GetProcAddress(d3d12Mod, "D3D12SerializeRootSignature"));
        procs.status = (procs.compile && procs.serializeRootSig) ? S_OK : E_FAIL;
        return procs;
    }();
    return kProcs;
}

// ---------------------------------------------------------------------------
// Dynamic PC amd_fidelityfx_dx12.dll Loader
// ---------------------------------------------------------------------------

std::filesystem::path GetModuleDirectory(HMODULE mod)
{
    std::vector<wchar_t> buf(512, L'\0');
    for (;;) {
        const DWORD len = ::GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0u) {
            return {};
        }
        if (len < buf.size() - 1u) {
            return std::filesystem::path(buf.data(), buf.data() + len).parent_path();
        }
        if (buf.size() >= 32768u) {
            return {};
        }
        buf.resize(buf.size() * 2u, L'\0');
    }
}

struct PcFfxRuntime {
    HMODULE module = nullptr;
    ffxFunctions ffx{};
    std::wstring loadedPath;

    bool IsReady() const noexcept
    {
        return module != nullptr &&
               ffx.CreateContext != nullptr &&
               ffx.DestroyContext != nullptr &&
               ffx.Configure != nullptr &&
               ffx.Query != nullptr &&
               ffx.Dispatch != nullptr;
    }
};

std::mutex g_pcRuntimeMutex;
std::atomic<uint32_t> g_pcRuntimeState{0u}; // 0=uninitialized, 1=ready
std::unique_ptr<PcFfxRuntime> g_pcRuntimeOwner;
const PcFfxRuntime* g_pcRuntimePtr = nullptr;

std::unique_ptr<PcFfxRuntime> TryLoadPcFfxRuntimeUnlocked()
{
    std::vector<std::filesystem::path> candidates;
    candidates.reserve(16);

    auto addCandidate = [&candidates](const std::filesystem::path& p) {
        if (p.empty()) {
            return;
        }
        const std::filesystem::path norm = p.lexically_normal();
        for (const auto& existing : candidates) {
            if (existing == norm) {
                return;
            }
        }
        candidates.push_back(norm);
    };

    // 1. Explicit env override
    {
        std::vector<wchar_t> envBuf(1024, L'\0');
        const DWORD envLen = ::GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_FSR_DLL_PATH",
            envBuf.data(),
            static_cast<DWORD>(envBuf.size()));
        if (envLen > 0u && envLen < envBuf.size()) {
            std::filesystem::path envPath(envBuf.data(), envBuf.data() + envLen);
            if (envPath.filename() == kPcFfxDx12DllName) {
                addCandidate(envPath);
            } else {
                addCandidate(envPath / kPcFfxDx12DllName);
            }
        }
    }

    // 2. Module dir (amd_fidelityfx_loader_xbox.dll location) and host EXE dir
    HMODULE selfMod = nullptr;
    std::filesystem::path selfDir;
    if (::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&TryLoadPcFfxRuntimeUnlocked),
            &selfMod) && selfMod != nullptr) {
        selfDir = GetModuleDirectory(selfMod);
    }
    const std::filesystem::path exeDir = GetModuleDirectory(nullptr);

    for (const auto& baseDir : {selfDir, exeDir}) {
        if (baseDir.empty()) {
            continue;
        }
        addCandidate(baseDir / kPcFfxDx12DllName);
        addCandidate(baseDir / L"bin" / kPcFfxDx12DllName);
        addCandidate(baseDir / L".." / L"bin" / kPcFfxDx12DllName);
        addCandidate(baseDir / L".." / L"third_party" / L"fidelityfx" / L"bin" / kPcFfxDx12DllName);
        addCandidate(baseDir / L".." / L".." / L"third_party" / L"fidelityfx" / L"bin" / kPcFfxDx12DllName);
        addCandidate(baseDir / L".." / L".." / L".." / L"third_party" / L"fidelityfx" / L"bin" / kPcFfxDx12DllName);
    }

    // 3. CWD relative search
    std::error_code cwdEc;
    const std::filesystem::path cwd = std::filesystem::current_path(cwdEc);
    if (!cwdEc && !cwd.empty()) {
        addCandidate(cwd / L"bin" / kPcFfxDx12DllName);
        addCandidate(cwd / L"project" / L"boxpcxs" / L"bin" / kPcFfxDx12DllName);
        addCandidate(cwd / L"project" / L"boxpcxs" / L"third_party" / L"fidelityfx" / L"bin" / kPcFfxDx12DllName);
        addCandidate(cwd / L"third_party" / L"fidelityfx" / L"bin" / kPcFfxDx12DllName);
    }

    auto tryLoad = [](const std::filesystem::path& path, DWORD flags) -> std::unique_ptr<PcFfxRuntime> {
        HMODULE mod = ::LoadLibraryExW(path.c_str(), nullptr, flags);
        if (!mod) {
            return nullptr;
        }
        // Pin the module so process teardown never races with DLL unload.
        HMODULE pinned = nullptr;
        if (::GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(mod),
                &pinned)) {
            ::FreeLibrary(mod);
            mod = pinned;
        }
        auto rt = std::make_unique<PcFfxRuntime>();
        rt->module = mod;
        rt->loadedPath = path.wstring();
        ffxLoadFunctions(&rt->ffx, mod);
        if (!rt->IsReady()) {
            return nullptr;
        }
        return rt;
    };

    for (const auto& candidate : candidates) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(candidate, ec) || ec) {
            continue;
        }
        if (auto rt = tryLoad(candidate, LOAD_WITH_ALTERED_SEARCH_PATH)) {
            TracePrintf("[pc_compat][ffx_xbox] Loaded PC SDK runtime: %ls\n", rt->loadedPath.c_str());
            return rt;
        }
    }

    auto fallbackRt = tryLoad(
        std::filesystem::path(kPcFfxDx12DllName),
        LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (fallbackRt) {
        TracePrintf("[pc_compat][ffx_xbox] Loaded PC SDK runtime via search path: %ls\n",
                    fallbackRt->loadedPath.c_str());
    } else {
        TracePrintf("[pc_compat][ffx_xbox] WARNING: PC amd_fidelityfx_dx12.dll not found; fallback mode only.\n");
    }
    return fallbackRt;
}

const PcFfxRuntime* GetPcFfxRuntime() noexcept
{
    if (g_pcRuntimeState.load(std::memory_order_acquire) != 0u) {
        return g_pcRuntimePtr;
    }
    std::lock_guard<std::mutex> lock(g_pcRuntimeMutex);
    if (g_pcRuntimeState.load(std::memory_order_relaxed) == 0u) {
        try {
            g_pcRuntimeOwner = TryLoadPcFfxRuntimeUnlocked();
            g_pcRuntimePtr = g_pcRuntimeOwner.get();
        } catch (...) {
            g_pcRuntimeOwner.reset();
            g_pcRuntimePtr = nullptr;
        }
        g_pcRuntimeState.store(1u, std::memory_order_release);
    }
    return g_pcRuntimePtr;
}

void ProbePcSdkProviderSnapshotIfUnset() noexcept
{
    // Safe to call outside DllMain (e.g. from F1 control panel ffxQuery).
    char provBuf[128]{};
    char dllBuf[512]{};
    ReadProviderSnapshot(provBuf, dllBuf);
    if (std::strcmp(provBuf, "none") != 0 && std::strcmp(dllBuf, "none") != 0) {
        return;
    }
    const PcFfxRuntime* rt = GetPcFfxRuntime();
    if (!rt || !rt->IsReady()) {
        return;
    }
    const char* versionLabel = "pc-sdk-ready";
    uint64_t count = 0u;
    ffxQueryDescGetVersions qCount{};
    qCount.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    qCount.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    qCount.device = nullptr;
    qCount.outputCount = &count;
    if (rt->ffx.Query(nullptr, &qCount.header) == FFX_API_RETURN_OK && count > 0u) {
        std::array<uint64_t, 8> ids{};
        std::array<const char*, 8> names{};
        uint64_t outCount = std::min<uint64_t>(count, ids.size());
        ffxQueryDescGetVersions qList{};
        qList.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        qList.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        qList.device = nullptr;
        qList.outputCount = &outCount;
        qList.versionIds = ids.data();
        qList.versionNames = names.data();
        if (rt->ffx.Query(nullptr, &qList.header) == FFX_API_RETURN_OK &&
            outCount > 0u && names[0] != nullptr && names[0][0] != '\0') {
            versionLabel = names[0];
        }
    }
    UpdateProviderSnapshot(versionLabel, rt->loadedPath);
}

// ---------------------------------------------------------------------------
// Format, State, and Capability Helpers
// ---------------------------------------------------------------------------

DXGI_FORMAT SanitizeScarlettDxgiFormat(DXGI_FORMAT fmt) noexcept
{
    switch (static_cast<uint32_t>(fmt)) {
    case kScarlettDxgiFormatR10G10B10_7E3_A2_FLOAT:
    case kScarlettDxgiFormatR10G10B10_6E4_A2_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case kScarlettDxgiFormatD16_UNORM_S8_UINT:
        return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case kScarlettDxgiFormatR16_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case kScarlettDxgiFormatX16_TYPELESS_G8_UINT:
        return DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    default:
        return fmt;
    }
}

DXGI_FORMAT ResolveUavCompatibleFormat(DXGI_FORMAT fmt) noexcept
{
    fmt = SanitizeScarlettDxgiFormat(fmt);
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
        return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R8_TYPELESS:
        return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R8G8_TYPELESS:
        return DXGI_FORMAT_R8G8_UNORM;
    default:
        return fmt;
    }
}

DXGI_FORMAT ResolveSrvCompatibleFormat(DXGI_FORMAT fmt) noexcept
{
    fmt = SanitizeScarlettDxgiFormat(fmt);
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8_TYPELESS:
        return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R8_TYPELESS:
        return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    default:
        return fmt;
    }
}

bool IsCompatibleTypedFfxFormatForTypeless(
    DXGI_FORMAT typelessFmt,
    uint32_t ffxFmt,
    bool allowSrgb) noexcept
{
    switch (typelessFmt) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R32G32B32A32_FLOAT ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R32G32B32A32_UINT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R8G8B8A8_SNORM ||
               (allowSrgb && ffxFmt == FFX_API_SURFACE_FORMAT_R8G8B8A8_SRGB);
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM ||
               (allowSrgb && ffxFmt == FFX_API_SURFACE_FORMAT_B8G8R8A8_SRGB);
    case DXGI_FORMAT_R16G16_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R16G16_FLOAT ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R16G16_UINT ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R16G16_SINT;
    case DXGI_FORMAT_R32_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R32_FLOAT ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R32_UINT;
    case DXGI_FORMAT_R8G8_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R8G8_UNORM ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R8G8_UINT;
    case DXGI_FORMAT_R16_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R16_FLOAT ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R16_UNORM ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R16_SNORM ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R16_UINT;
    case DXGI_FORMAT_R8_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R8_UNORM ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R8_UINT;
    default:
        return false;
    }
}

bool IsSrgbFormat(DXGI_FORMAT fmt) noexcept
{
    return fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

D3D12_RESOURCE_STATES FfxStateToD3D12State(uint32_t ffxState) noexcept
{
    if (ffxState == 0u || ffxState == FFX_API_RESOURCE_STATE_COMMON) {
        return D3D12_RESOURCE_STATE_COMMON;
    }
    if (ffxState == FFX_API_RESOURCE_STATE_GENERIC_READ) {
        return D3D12_RESOURCE_STATE_GENERIC_READ;
    }
    D3D12_RESOURCE_STATES out = D3D12_RESOURCE_STATE_COMMON;
    if (ffxState & FFX_API_RESOURCE_STATE_UNORDERED_ACCESS) {
        out |= D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    if (ffxState & FFX_API_RESOURCE_STATE_COMPUTE_READ) {
        out |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    if (ffxState & FFX_API_RESOURCE_STATE_PIXEL_READ) {
        out |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }
    if (ffxState & FFX_API_RESOURCE_STATE_COPY_SRC) {
        out |= D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    if (ffxState & FFX_API_RESOURCE_STATE_COPY_DEST) {
        out |= D3D12_RESOURCE_STATE_COPY_DEST;
    }
    if (ffxState & FFX_API_RESOURCE_STATE_INDIRECT_ARGUMENT) {
        out |= D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    }
    if (ffxState & FFX_API_RESOURCE_STATE_PRESENT) {
        out |= D3D12_RESOURCE_STATE_PRESENT;
    }
    if (ffxState & FFX_API_RESOURCE_STATE_RENDER_TARGET) {
        out |= D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    return out;
}

bool IsD3D12StateComputeReadable(D3D12_RESOURCE_STATES st) noexcept
{
    constexpr D3D12_RESOURCE_STATES kWriteMask =
        D3D12_RESOURCE_STATE_RENDER_TARGET |
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
        D3D12_RESOURCE_STATE_DEPTH_WRITE |
        D3D12_RESOURCE_STATE_STREAM_OUT |
        D3D12_RESOURCE_STATE_COPY_DEST |
        D3D12_RESOURCE_STATE_RESOLVE_DEST;
    return (st & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) != 0 &&
           (st & kWriteMask) == 0;
}

struct ScopedFfxResourceStates {
    struct Entry {
        ID3D12Resource* resource = nullptr;
        D3D12_RESOURCE_STATES before = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_STATES during = D3D12_RESOURCE_STATE_COMMON;
    };
    std::array<Entry, 8u> transitions{};
    UINT count = 0u;
    ID3D12Resource* trailingUavResource = nullptr;
    ID3D12GraphicsCommandList* enteredList = nullptr;

    uint32_t PrepareInput(ID3D12Resource* res, uint32_t currentFfxState) noexcept
    {
        if (!res) {
            return currentFfxState;
        }
        const D3D12_RESOURCE_STATES cur = FfxStateToD3D12State(currentFfxState);
        if (IsD3D12StateComputeReadable(cur)) {
            return currentFfxState;
        }
        for (UINT i = 0u; i < count; ++i) {
            if (transitions[i].resource == res) {
                return FFX_API_RESOURCE_STATE_COMPUTE_READ;
            }
        }
        if (count < transitions.size()) {
            transitions[count++] = {res, cur, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        }
        return FFX_API_RESOURCE_STATE_COMPUTE_READ;
    }

    uint32_t PrepareUavOutput(ID3D12Resource* res, uint32_t currentFfxState, bool emitTrailingUavIfAlreadyUav) noexcept
    {
        if (!res) {
            return currentFfxState;
        }
        const D3D12_RESOURCE_STATES cur = FfxStateToD3D12State(currentFfxState);
        if (cur == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            if (emitTrailingUavIfAlreadyUav) {
                trailingUavResource = res;
            }
            return FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        for (UINT i = 0u; i < count; ++i) {
            if (transitions[i].resource == res) {
                transitions[i].during = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                return FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
            }
        }
        if (count < transitions.size()) {
            transitions[count++] = {res, cur, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        }
        return FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
    }

    void Enter(ID3D12GraphicsCommandList* cmdList) noexcept
    {
        if (!cmdList || count == 0u) {
            return;
        }
        std::array<D3D12_RESOURCE_BARRIER, 8u> barriers{};
        for (UINT i = 0u; i < count; ++i) {
            barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[i].Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            barriers[i].Transition = {
                transitions[i].resource,
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                transitions[i].before,
                transitions[i].during,
            };
        }
        cmdList->ResourceBarrier(count, barriers.data());
        enteredList = cmdList;
    }

    void EmitTrailingUavIfNeeded(ID3D12GraphicsCommandList* cmdList) noexcept
    {
        if (cmdList && trailingUavResource) {
            D3D12_RESOURCE_BARRIER uav{};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            uav.UAV.pResource = trailingUavResource;
            cmdList->ResourceBarrier(1u, &uav);
            trailingUavResource = nullptr;
        }
    }

    void Exit() noexcept
    {
        if (!enteredList || count == 0u) {
            enteredList = nullptr;
            return;
        }
        std::array<D3D12_RESOURCE_BARRIER, 8u> barriers{};
        for (UINT i = 0u; i < count; ++i) {
            barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[i].Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            barriers[i].Transition = {
                transitions[i].resource,
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                transitions[i].during,
                transitions[i].before,
            };
        }
        enteredList->ResourceBarrier(count, barriers.data());
        enteredList = nullptr;
    }

    ~ScopedFfxResourceStates() noexcept { Exit(); }
};

bool ResolvePassProbeLogPath(std::wstring& outPath) noexcept
{
    outPath.clear();
    auto hasNonEmptyEnabled = [](const wchar_t* name) noexcept -> bool {
        wchar_t val[128]{};
        const DWORD n = ::GetEnvironmentVariableW(name, val, static_cast<DWORD>(ARRAYSIZE(val)));
        if (n == 0u || n >= ARRAYSIZE(val)) {
            return false;
        }
        val[n] = L'\0';
        return _wcsicmp(val, L"0") != 0 && _wcsicmp(val, L"false") != 0 && _wcsicmp(val, L"off") != 0;
    };
    if (!hasNonEmptyEnabled(L"PC_COMPAT_D3D12_PASS_PROBE_FRAMES") &&
        !hasNonEmptyEnabled(L"PC_COMPAT_FFX_PROBE_LOG")) {
        return false;
    }
    auto tryDirEnv = [](const wchar_t* name, std::wstring& dirOut) noexcept -> bool {
        wchar_t buf[512]{};
        const DWORD n = ::GetEnvironmentVariableW(name, buf, static_cast<DWORD>(ARRAYSIZE(buf)));
        if (n == 0u || n >= ARRAYSIZE(buf)) {
            return false;
        }
        DWORD trimmed = n;
        while (trimmed > 0u && (buf[trimmed - 1u] == L'\\' || buf[trimmed - 1u] == L'/')) {
            --trimmed;
        }
        if (trimmed == 0u) {
            return false;
        }
        buf[trimmed] = L'\0';
        static_cast<void>(::CreateDirectoryW(buf, nullptr));
        dirOut.assign(buf, trimmed);
        return true;
    };
    std::wstring dir;
    if (!tryDirEnv(L"PC_COMPAT_D3D12_PASS_PROBE_DIR", dir) &&
        !tryDirEnv(L"PC_COMPAT_D3D12_CAPTURE_GBUFFER_DIR", dir) &&
        !tryDirEnv(L"PC_COMPAT_D3D12_CAPTURE_PRESENT_DIR", dir)) {
        wchar_t telBuf[512]{};
        const DWORD tn = ::GetEnvironmentVariableW(
            L"PC_COMPAT_TELEMETRY_FILE", telBuf, static_cast<DWORD>(ARRAYSIZE(telBuf)));
        if (tn > 0u && tn < ARRAYSIZE(telBuf)) {
            const std::filesystem::path p(std::wstring(telBuf, tn));
            const auto parent = p.parent_path();
            if (!parent.empty()) {
                dir = parent.wstring();
            }
        }
    }
    if (dir.empty()) {
        return false;
    }
    outPath = dir + L"\\ffx_dispatch_probe.log";
    return true;
}

void AppendPassProbeLogLine(const std::wstring& path, const char* line) noexcept
{
    if (path.empty() || !line || line[0] == '\0') {
        return;
    }
    static std::mutex s_probeLogMutex;
    std::lock_guard<std::mutex> lock(s_probeLogMutex);
    HANDLE file = ::CreateFileW(
        path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    const DWORD len = static_cast<DWORD>(std::strlen(line));
    DWORD written = 0u;
    static_cast<void>(::WriteFile(file, line, len, &written, nullptr));
    ::CloseHandle(file);
}

uint64_t QueryQpcNow() noexcept
{
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return li.QuadPart > 0 ? static_cast<uint64_t>(li.QuadPart) : 0ull;
}

double QpcDeltaToUs(uint64_t deltaTicks) noexcept
{
    static const double kTicksToUs = []() noexcept -> double {
        LARGE_INTEGER freq{};
        ::QueryPerformanceFrequency(&freq);
        return freq.QuadPart > 0 ? (1000000.0 / static_cast<double>(freq.QuadPart)) : 0.0;
    }();
    return static_cast<double>(deltaTicks) * kTicksToUs;
}

FfxApiResource BuildRefreshedFfxResourceFromDesc(
    ID3D12Resource* nativeRes,
    const D3D12_RESOURCE_DESC& d,
    uint32_t ffxState,
    bool isDepth,
    bool isUavOutput = false,
    uint32_t callerFfxFormatHint = FFX_API_SURFACE_FORMAT_UNKNOWN) noexcept
{
    FfxApiResource out{};
    if (!nativeRes) {
        return out;
    }

    out.resource = nativeRes;
    out.state = ffxState;
    const DXGI_FORMAT sanitized = SanitizeScarlettDxgiFormat(d.Format);

    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        out.description.flags = FFX_API_RESOURCE_FLAGS_NONE;
        out.description.usage = FFX_API_RESOURCE_USAGE_UAV;
        out.description.size = static_cast<uint32_t>(d.Width);
        out.description.stride = static_cast<uint32_t>(d.Height);
        out.description.type = FFX_API_RESOURCE_TYPE_BUFFER;
    } else {
        out.description.flags = FFX_API_RESOURCE_FLAGS_NONE;
        if (sanitized == DXGI_FORMAT_D16_UNORM || sanitized == DXGI_FORMAT_D32_FLOAT) {
            out.description.usage = FFX_API_RESOURCE_USAGE_DEPTHTARGET;
        } else if (sanitized == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                   sanitized == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) {
            out.description.usage = FFX_API_RESOURCE_USAGE_DEPTHTARGET | FFX_API_RESOURCE_USAGE_STENCILTARGET;
        } else {
            out.description.usage = FFX_API_RESOURCE_USAGE_READ_ONLY;
        }
        if ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
            out.description.usage |= FFX_API_RESOURCE_USAGE_UAV;
        }
        out.description.width = static_cast<uint32_t>(d.Width);
        out.description.height = static_cast<uint32_t>(d.Height);
        out.description.depth = static_cast<uint32_t>(d.DepthOrArraySize);
        out.description.mipCount = static_cast<uint32_t>(d.MipLevels);

        switch (d.Dimension) {
        case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
            out.description.type = FFX_API_RESOURCE_TYPE_TEXTURE1D;
            break;
        case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
            out.description.type = (d.DepthOrArraySize == 6u)
                ? FFX_API_RESOURCE_TYPE_TEXTURE_CUBE
                : FFX_API_RESOURCE_TYPE_TEXTURE2D;
            break;
        case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
            out.description.type = FFX_API_RESOURCE_TYPE_TEXTURE3D;
            break;
        default:
            out.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
            break;
        }
    }

    uint32_t ffxFmt = FFX_API_SURFACE_FORMAT_UNKNOWN;
    if (!isDepth &&
        IsCompatibleTypedFfxFormatForTypeless(sanitized, callerFfxFormatHint, !isUavOutput)) {
        ffxFmt = callerFfxFormatHint;
    } else {
        const DXGI_FORMAT typedForFfx = isDepth
            ? sanitized
            : (isUavOutput ? ResolveUavCompatibleFormat(sanitized) : ResolveSrvCompatibleFormat(sanitized));
        ffxFmt = ffxApiGetSurfaceFormatDX12(typedForFfx);
        if (ffxFmt == FFX_API_SURFACE_FORMAT_UNKNOWN && sanitized == DXGI_FORMAT_R16G16_SINT) {
            ffxFmt = FFX_API_SURFACE_FORMAT_R16G16_SINT;
        }
    }
    out.description.format = ffxFmt;

    if (isDepth) {
        switch (sanitized) {
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
            out.description.format = FFX_API_SURFACE_FORMAT_R32_FLOAT;
            out.description.usage |= FFX_API_RESOURCE_USAGE_DEPTHTARGET;
            break;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
            out.description.format = FFX_API_SURFACE_FORMAT_R32_FLOAT;
            out.description.usage |= FFX_API_RESOURCE_USAGE_DEPTHTARGET | FFX_API_RESOURCE_USAGE_STENCILTARGET;
            break;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
            // This format has no direct SDK SRV representation. The dispatch
            // path must first sample the depth plane into a standalone R32_FLOAT.
            out.description.format = FFX_API_SURFACE_FORMAT_UNKNOWN;
            break;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_UNORM:
            out.description.format = FFX_API_SURFACE_FORMAT_R16_UNORM;
            out.description.usage |= FFX_API_RESOURCE_USAGE_DEPTHTARGET;
            break;
        default:
            break;
        }
    }

    if ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0) {
        out.description.usage |= FFX_API_RESOURCE_USAGE_RENDERTARGET;
    }
    return out;
}

FfxApiResource BuildRefreshedFfxResource(
    ID3D12Resource* nativeRes,
    uint32_t ffxState,
    bool isDepth,
    bool isUavOutput = false,
    uint32_t callerFfxFormatHint = FFX_API_SURFACE_FORMAT_UNKNOWN) noexcept
{
    if (!nativeRes) {
        return FfxApiResource{};
    }
    const D3D12_RESOURCE_DESC d = nativeRes->GetDesc();
    return BuildRefreshedFfxResourceFromDesc(nativeRes, d, ffxState, isDepth, isUavOutput, callerFfxFormatHint);
}

bool DeviceSupportsPcFsr3(ID3D12Device* device) noexcept
{
    if (!device) {
        return false;
    }
    D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_2};
    D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
    const bool smOk =
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
        (sm.HighestShaderModel >= D3D_SHADER_MODEL_6_2);
    const bool uavOk =
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts))) &&
        (opts.TypedUAVLoadAdditionalFormats != FALSE);
    return smOk && uavOk;
}

using PfnCreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);

PfnCreateDXGIFactory1 GetCreateDXGIFactory1Proc() noexcept
{
    static const PfnCreateDXGIFactory1 kProc = []() noexcept -> PfnCreateDXGIFactory1 {
        HMODULE dxgiMod = nullptr;
        constexpr wchar_t kDxgiSuffix[] = L"\\dxgi.dll";
        if (FAILED(pc_compat::LoadPinnedSystem32Module(kDxgiSuffix, ARRAYSIZE(kDxgiSuffix), dxgiMod)) || !dxgiMod) {
            return nullptr;
        }
        return std::bit_cast<PfnCreateDXGIFactory1>(::GetProcAddress(dxgiMod, "CreateDXGIFactory1"));
    }();
    return kProc;
}

bool IsSoftwareWarpAdapter(ID3D12Device* device) noexcept
{
    if (!device) {
        return false;
    }
    const PfnCreateDXGIFactory1 createFactory = GetCreateDXGIFactory1Proc();
    if (!createFactory) {
        return false;
    }
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(createFactory(IID_PPV_ARGS(&factory))) || !factory) {
        return false;
    }
    const LUID luid = device->GetAdapterLuid();
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))) || !adapter) {
        return false;
    }
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(adapter->GetDesc1(&desc))) {
        return false;
    }
    if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) {
        return true;
    }
    // Microsoft Basic Render Driver (WARP)
    return desc.VendorId == 0x1414u && desc.DeviceId == 0x008Cu;
}

uint64_t EstimateUpscalerVramBytes(uint32_t renderW, uint32_t renderH, uint32_t upscaleW, uint32_t upscaleH) noexcept
{
    const uint64_t displayPx = static_cast<uint64_t>(upscaleW) * static_cast<uint64_t>(upscaleH);
    const uint64_t renderPx = static_cast<uint64_t>(renderW) * static_cast<uint64_t>(renderH);
    const uint64_t raw = displayPx * 24ull + renderPx * 12ull + 8ull * 1024ull * 1024ull;
    return (raw + (1024ull * 1024ull - 1ull)) & ~(1024ull * 1024ull - 1ull);
}

// ---------------------------------------------------------------------------
// Mathematical Fallbacks for Pure Query Functions (exact AMD FSR 3.1 formulas)
// ---------------------------------------------------------------------------

float FallbackRatioFromQualityMode(uint32_t mode) noexcept
{
    switch (mode) {
    case FFX_UPSCALE_QUALITY_MODE_NATIVEAA:          return 1.0f;
    case FFX_UPSCALE_QUALITY_MODE_QUALITY:           return 1.5f;
    case FFX_UPSCALE_QUALITY_MODE_BALANCED:          return 1.7f;
    case FFX_UPSCALE_QUALITY_MODE_PERFORMANCE:       return 2.0f;
    case FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE: return 3.0f;
    default:                                         return 0.0f;
    }
}

float HaltonSequence(int32_t index, int32_t base) noexcept
{
    float f = 1.0f;
    float r = 0.0f;
    int32_t current = index;
    while (current > 0) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(current % base);
        current /= base;
    }
    return r;
}

// ---------------------------------------------------------------------------
// Lightweight Bilinear + Unsharp-Mask Compute Fallback (for WARP / missing MV)
// ---------------------------------------------------------------------------

constexpr const char kFallbackUpscaleHlsl[] = R"(
cbuffer Params : register(b0)
{
    uint gRenderW;
    uint gRenderH;
    uint gOutputW;
    uint gOutputH;
    float gSharpness;
    uint gEnableSharpening;
    uint gSrcTexW;
    uint gSrcTexH;
};

Texture2D<float4> gInput : register(t0);
RWTexture2D<float4> gOutput : register(u0);
SamplerState gLinearClamp : register(s0);

float4 SampleClampedBilinear(float2 uv, float2 invTex, float2 minUv, float2 maxUv)
{
    float2 texUv = clamp(uv * float2(float(gRenderW), float(gRenderH)) * invTex, minUv, maxUv);
    return gInput.SampleLevel(gLinearClamp, texUv, 0.0);
}

[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= gOutputW || tid.y >= gOutputH) {
        return;
    }
    float2 invOut = float2(1.0 / max(1.0, float(gOutputW)), 1.0 / max(1.0, float(gOutputH)));
    float2 uv = (float2(tid.xy) + 0.5) * invOut;
    float2 invTex = float2(1.0 / max(1.0, float(gSrcTexW)), 1.0 / max(1.0, float(gSrcTexH)));
    float2 minUv = 0.5 * invTex;
    float2 maxUv = max(minUv, (float2(float(gRenderW), float(gRenderH)) - 0.5) * invTex);
    float4 center = SampleClampedBilinear(uv, invTex, minUv, maxUv);
    if (gEnableSharpening != 0u && gSharpness > 0.001) {
        float2 texel = float2(1.0 / max(1.0, float(gRenderW)), 1.0 / max(1.0, float(gRenderH)));
        float4 n = SampleClampedBilinear(uv + float2(0.0, -texel.y), invTex, minUv, maxUv);
        float4 s = SampleClampedBilinear(uv + float2(0.0,  texel.y), invTex, minUv, maxUv);
        float4 w = SampleClampedBilinear(uv + float2(-texel.x, 0.0), invTex, minUv, maxUv);
        float4 e = SampleClampedBilinear(uv + float2( texel.x, 0.0), invTex, minUv, maxUv);
        float4 blur = 0.25 * (n + s + w + e);
        float4 mn = min(center, min(min(n, s), min(w, e)));
        float4 mx = max(center, max(max(n, s), max(w, e)));
        float4 sharpened = center + (center - blur) * (gSharpness * 0.65);
        center = clamp(sharpened, mn, mx);
    }
    center = float4(
        (isnan(center.r) || isinf(center.r)) ? 0.0 : max(center.r, 0.0),
        (isnan(center.g) || isinf(center.g)) ? 0.0 : max(center.g, 0.0),
        (isnan(center.b) || isinf(center.b)) ? 0.0 : max(center.b, 0.0),
        (isnan(center.a) || isinf(center.a)) ? 1.0 : saturate(center.a));
    gOutput[tid.xy] = center;
}
)";

constexpr const char kInputUnpackHlsl[] = R"(
cbuffer Params : register(b0)
{
    uint gWidth;
    uint gHeight;
};
#if defined(PACKED_HDR)
Texture2D<uint> gInput : register(t0);
RWTexture2D<float4> gOutput : register(u0);
#else
Texture2D<float> gInput : register(t0);
RWTexture2D<float> gOutput : register(u0);
#endif

[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= gWidth || tid.y >= gHeight)
        return;
#if defined(PACKED_HDR)
    const uint packed = gInput.Load(int3(tid.xy, 0));
    const uint3 mantissa = (packed.xxx >> uint3(0, 9, 18)) & 511u;
    const float scale = exp2(float(packed >> 27) - 24.0);
    gOutput[tid.xy] = float4(float3(mantissa) * scale, 1.0);
#else
    gOutput[tid.xy] = gInput.Load(int3(tid.xy, 0));
#endif
}
)";

ComPtr<ID3DBlob> CompileFfxComputeShader(const char* source, size_t bytes, const char* name,
                                          const D3D_SHADER_MACRO* defines = nullptr) noexcept
{
    const auto& procs = GetSystemD3DProcs();
    ComPtr<ID3DBlob> code;
    if (SUCCEEDED(procs.status) && procs.compile) {
        (void)procs.compile(source, bytes, name, defines, nullptr, "CSMain", "cs_5_0",
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u, &code, nullptr);
    }
    return code;
}

ID3DBlob* GetInputUnpackShader(bool packedHdr) noexcept
{
    if (packedHdr) {
        static constexpr D3D_SHADER_MACRO defines[] = {{"PACKED_HDR", "1"}, {nullptr, nullptr}};
        static const auto shader = CompileFfxComputeShader(
            kInputUnpackHlsl, sizeof(kInputUnpackHlsl) - 1u, "ffx_xbox_packed_hdr_unpack.hlsl", defines);
        return shader.Get();
    }
    static const auto shader = CompileFfxComputeShader(
        kInputUnpackHlsl, sizeof(kInputUnpackHlsl) - 1u, "ffx_xbox_depth_unpack.hlsl");
    return shader.Get();
}

bool NeedsPackedHdrUnpack(DXGI_FORMAT storage, uint32_t formatHint) noexcept
{
    return (storage == DXGI_FORMAT_R32_TYPELESS || storage == DXGI_FORMAT_R32_UINT) &&
           formatHint == FFX_API_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP;
}

// ---------------------------------------------------------------------------
// Wrapper Context State
// ---------------------------------------------------------------------------

struct FallbackDescriptorPage {
    ComPtr<ID3D12DescriptorHeap> heap;
    D3D12_CPU_DESCRIPTOR_HANDLE cpuStart{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpuStart{};

    UINT ClaimPair() noexcept
    {
        uint64_t used = inUse.load(std::memory_order_relaxed);
        while (used != UINT64_MAX) {
            const UINT pair = static_cast<UINT>(std::countr_zero(~used));
            if (inUse.compare_exchange_weak(
                    used, used | (1ull << pair), std::memory_order_acquire, std::memory_order_relaxed)) {
                return pair;
            }
        }
        return kFallbackDescriptorPairs;
    }

    void ReleasePair(UINT pair) noexcept
    {
        inUse.fetch_and(~(1ull << pair), std::memory_order_release);
    }

private:
    static_assert(kFallbackDescriptorPairs == 64u);
    std::atomic<uint64_t> inUse{0u};
};

// D3D12 descriptors do not own resources. Pin the slot and everything the
// commands reference until the recording and its last submission release it.
class FallbackDispatchBinding final : public IUnknown {
public:
    FallbackDispatchBinding(
        std::shared_ptr<FallbackDescriptorPage> page, UINT pair,
        ID3D12RootSignature* root, ID3D12PipelineState* pso,
        ID3D12Resource* src, ID3D12Resource* dst, ID3D12Resource* finalOutput) noexcept
        : page_(std::move(page)), pair_(pair), root_(root), pso_(pso),
          src_(src), dst_(dst), finalOutput_(finalOutput != dst ? finalOutput : nullptr)
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG remaining = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (remaining == 0u) delete this;
        return remaining;
    }

    ID3D12DescriptorHeap* Heap() const noexcept { return page_->heap.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE CpuStart(UINT inc) const noexcept
    {
        return {page_->cpuStart.ptr + static_cast<SIZE_T>(pair_) * 2u * inc};
    }
    D3D12_GPU_DESCRIPTOR_HANDLE GpuStart(UINT inc) const noexcept
    {
        return {page_->gpuStart.ptr + static_cast<UINT64>(pair_) * 2u * inc};
    }

private:
    ~FallbackDispatchBinding() noexcept { page_->ReleasePair(pair_); }

    std::atomic<ULONG> refs_{1u};
    std::shared_ptr<FallbackDescriptorPage> page_;
    UINT pair_;
    ComPtr<ID3D12RootSignature> root_;
    ComPtr<ID3D12PipelineState> pso_;
    ComPtr<ID3D12Resource> src_;
    ComPtr<ID3D12Resource> dst_;
    ComPtr<ID3D12Resource> finalOutput_;
};

HRESULT PinFfxRecordingLeaseModule() noexcept
{
    // A submitted or replayable Scarlett recording can release the binding
    // after the FFX caller destroys its context and unloads the loader DLL.
    static const HRESULT status = []() noexcept {
        return pc_compat::PinModuleContainingAddress(
            reinterpret_cast<const void*>(&PinFfxRecordingLeaseModule))
            ? S_OK : HRESULT_FROM_WIN32(::GetLastError());
    }();
    return status;
}

HRESULT GetFallbackNativeResourceIdentity(ID3D12Resource* resource, uint64_t& identity) noexcept
{
    // Native lists expose neither submission nor reset to FFX. A private
    // resource identity lets them share immutable descriptors without pinning
    // application textures or confusing a recycled COM pointer with its predecessor.
    struct IdentityTag {
        GUID guid{};
        HRESULT hr = E_FAIL;
    };
    static const IdentityTag tag = []() noexcept {
        IdentityTag result{};
        // Use a fresh tag for each DLL instance so surviving resources cannot
        // collide with the sequence after an unload and reload.
        const HMODULE ole32 = ::LoadLibraryExW(L"ole32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!ole32) {
            result.hr = HRESULT_FROM_WIN32(::GetLastError());
            return result;
        }
        using CreateGuid = HRESULT (WINAPI*)(GUID*);
        const auto createGuid = std::bit_cast<CreateGuid>(::GetProcAddress(ole32, "CoCreateGuid"));
        if (createGuid) result.hr = createGuid(&result.guid);
        ::FreeLibrary(ole32);
        return result;
    }();
    if (FAILED(tag.hr)) return tag.hr;

    UINT size = sizeof(identity);
    if (SUCCEEDED(resource->GetPrivateData(tag.guid, &size, &identity)) &&
        size == sizeof(identity) && identity != 0ull) {
        return S_OK;
    }
    static std::atomic<uint64_t> nextIdentity{1ull};
    identity = nextIdentity.fetch_add(1ull, std::memory_order_relaxed);
    return resource->SetPrivateData(tag.guid, sizeof(identity), &identity);
}

struct ShimUpscaleContext final : IUnknown {
    static constexpr uint64_t kMagic = 0x58424F5846465833ull; // "XBOXFFX3"

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override { return ReleaseContext(); }

    ULONG ReleaseContext(ffxReturnCode_t* immediateStatus = nullptr,
                         const ffxAllocationCallbacks* immediateCallbacks = nullptr) noexcept
    {
        const ULONG remaining = refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (remaining == 0u) {
            if (pcContext) {
                const auto* callbacks = createdWithMemCb
                    ? (immediateCallbacks ? immediateCallbacks : &savedMemCb) : nullptr;
                const ffxReturnCode_t rc = runtime->ffx.DestroyContext(&pcContext, callbacks);
                if (immediateStatus) *immediateStatus = rc;
                if (rc != FFX_API_RETURN_OK) RecordTelemetryError(rc, "destroy_pc_sdk");
            }
            delete this;
        }
        return remaining;
    }

    HRESULT RetainForPcDispatch(bool wrapped, IScarlettExternalRecordingLifetime* lifetime,
                                ID3D12Resource* scratch = nullptr) noexcept
    {
        if (!wrapped) return S_OK; // Raw D3D12 callers own submission synchronization.
        // A native device using guest allocation callbacks cannot be retired on a wrapped
        // list: callback user data may cease to exist when the public context is destroyed.
        if (!lifetime || createdWithMemCb || usesGuestMessageCallback) return E_NOINTERFACE;
        const HRESULT pinHr = PinFfxRecordingLeaseModule();
        if (FAILED(pinHr)) return pinHr;
        const HRESULT retainHr = lifetime->RetainExternalRecordingObject(this);
        if (FAILED(retainHr) || !scratch) return retainHr;
        return lifetime->RetainExternalRecordingObject(scratch);
    }

    std::atomic<ULONG> refs{1u};
    uint64_t magic = kMagic;
    const PcFfxRuntime* runtime = nullptr;
    ffxContext pcContext = nullptr;
    ComPtr<ID3D12Device> nativeDevice;
    uint32_t maxRenderWidth = 0u;
    uint32_t maxRenderHeight = 0u;
    uint32_t maxUpscaleWidth = 0u;
    uint32_t maxUpscaleHeight = 0u;
    uint32_t pcMaxRenderWidth = 0u;
    uint32_t pcMaxRenderHeight = 0u;
    uint32_t createFlags = 0u;
    uint64_t negotiatedVersionId = kFallbackProviderVersionId;
    std::string providerVersionName = kFallbackProviderVersionName;
    bool fallbackMode = false;
    bool isWarpAdapter = false;
    bool fallbackAllowed = false;
    bool createdWithMemCb = false;
    bool usesGuestMessageCallback = false;
    bool passProbeEnabled = false;
    std::wstring passProbeLogPath;
    std::atomic<uint64_t> passProbeSeq{0u};
    ffxAllocationCallbacks savedMemCb{};

    // Protected by mutex_
    std::mutex mutex;
    ComPtr<ID3D12Resource> uavScratch;
    D3D12_RESOURCE_DESC uavScratchDesc{};
    struct InputScratch {
        ComPtr<ID3D12Resource> texture;
        D3D12_RESOURCE_DESC desc{};
    };
    InputScratch depthInput;
    std::array<InputScratch, 2u> packedColorInputs;
    PfnBoxPcXsTagUpscalerResourceV1 tagUpscalerResource = nullptr;
    // The SDK requires the translated create chain to stay live until destroy.
    ffxCreateContextDescUpscale pcCreateDesc{};
    ffxCreateBackendDX12Desc pcBackendDesc{};
    ffxOverrideVersion pcOverrideDesc{};
    bool hasDispatchedPcSdk = false;
    uint32_t lastDispatchedRenderW = 0u;
    uint32_t lastDispatchedRenderH = 0u;
    uint32_t lastDispatchedUpscaleW = 0u;
    uint32_t lastDispatchedUpscaleH = 0u;

    // Lazy fallback compute pipeline (only created if fallback dispatch is actually invoked)
    ComPtr<ID3D12RootSignature> computeRootSig;
    ComPtr<ID3D12PipelineState> fallbackPso;
    ComPtr<ID3D12PipelineState> depthUnpackPso;
    ComPtr<ID3D12PipelineState> hdrUnpackPso;
    UINT fallbackDescInc = 0u;
    std::vector<std::shared_ptr<FallbackDescriptorPage>> fallbackDescriptorPages;
    std::shared_ptr<FallbackDescriptorPage> nativeFallbackLastPage;
    std::map<std::pair<uint64_t, uint64_t>, ComPtr<FallbackDispatchBinding>> nativeFallbackBindings;

    bool EnsureUpscalerTextureLocked(ComPtr<ID3D12Resource>& scratch, D3D12_RESOURCE_DESC& desc,
                                      uint32_t width, uint32_t height, DXGI_FORMAT fmt,
                                      D3D12_RESOURCE_STATES initialState) noexcept
    {
        if (scratch && desc.Width == width && desc.Height == height && desc.Format == fmt) {
            return true;
        }
        if (!nativeDevice || width == 0u || height == 0u || fmt == DXGI_FORMAT_UNKNOWN) {
            return false;
        }
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = width;
        rd.Height = height;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.Format = fmt;
        rd.SampleDesc.Count = 1u;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        ComPtr<ID3D12Resource> created;
        if (FAILED(nativeDevice->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &rd, initialState, nullptr, IID_PPV_ARGS(&created)))) {
            return false;
        }
        if (tagUpscalerResource) {
            const HRESULT tagHr = tagUpscalerResource(nativeDevice.Get(), created.Get());
            if (FAILED(tagHr)) {
                TracePrintf("[pc_compat][ffx_xbox] scratch accounting failed hr=0x%08X.\n",
                            static_cast<unsigned>(tagHr));
            }
        }
        scratch = std::move(created);
        desc = rd;
        return true;
    }

    bool EnsureComputeRootLocked() noexcept
    {
        if (computeRootSig) return true;
        const auto& procs = GetSystemD3DProcs();
        if (!nativeDevice || FAILED(procs.status) || !procs.serializeRootSig) return false;

        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = 1u;
        ranges[0].BaseShaderRegister = 0u;
        ranges[0].OffsetInDescriptorsFromTableStart = 0u;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = 1u;
        ranges[1].BaseShaderRegister = 0u;
        ranges[1].OffsetInDescriptorsFromTableStart = 1u;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0u;
        params[0].Constants.Num32BitValues = 8u;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 2u;
        params[1].DescriptorTable.pDescriptorRanges = ranges;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_STATIC_SAMPLER_DESC linearSampler{};
        linearSampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        linearSampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        linearSampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        linearSampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        linearSampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        linearSampler.MinLOD = 0.0f;
        linearSampler.MaxLOD = D3D12_FLOAT32_MAX;
        linearSampler.ShaderRegister = 0u;
        linearSampler.RegisterSpace = 0u;
        linearSampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = 2u;
        rsDesc.pParameters = params;
        rsDesc.NumStaticSamplers = 1u;
        rsDesc.pStaticSamplers = &linearSampler;
        ComPtr<ID3DBlob> sigBlob;
        ComPtr<ID3DBlob> errBlob;
        if (FAILED(procs.serializeRootSig(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob)) || !sigBlob) {
            return false;
        }
        if (FAILED(nativeDevice->CreateRootSignature(
                0u, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                IID_PPV_ARGS(&computeRootSig)))) {
            return false;
        }

        fallbackDescInc = nativeDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        return true;
    }

    bool EnsureComputePipelineLocked(ComPtr<ID3D12PipelineState>& pso, ID3DBlob* shader) noexcept
    {
        if (pso) return true;
        if (!shader || !EnsureComputeRootLocked()) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = computeRootSig.Get();
        desc.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
        return SUCCEEDED(nativeDevice->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso)));
    }

    HRESULT AcquireComputeBindingLocked(
        IScarlettExternalRecordingLifetime* recordingLifetime, ID3D12PipelineState* pso,
        ID3D12Resource* srcColor, DXGI_FORMAT srvFormat,
        ID3D12Resource* dstUavTarget, DXGI_FORMAT uavFormat,
        ID3D12Resource* finalOutput,
        ComPtr<FallbackDispatchBinding>& out) noexcept
    try {
        std::pair<uint64_t, uint64_t> nativeKey{};
        if (recordingLifetime) {
            const HRESULT hr = PinFfxRecordingLeaseModule();
            if (FAILED(hr)) return hr;
        } else {
            HRESULT hr = GetFallbackNativeResourceIdentity(srcColor, nativeKey.first);
            if (FAILED(hr)) return hr;
            hr = GetFallbackNativeResourceIdentity(dstUavTarget, nativeKey.second);
            if (FAILED(hr)) return hr;
            // The caller keeps its native resources alive through execution.
            // Keep the descriptor pair immutable until context destruction.
            const auto existing = nativeFallbackBindings.find(nativeKey);
            if (existing != nativeFallbackBindings.end()) {
                out = existing->second;
                return S_OK;
            }
        }

        std::shared_ptr<FallbackDescriptorPage> page;
        UINT pair = kFallbackDescriptorPairs;
        if (recordingLifetime) {
            for (const auto& existing : fallbackDescriptorPages) {
                pair = existing->ClaimPair();
                if (pair != kFallbackDescriptorPairs) {
                    page = existing;
                    break;
                }
            }
        } else if (nativeFallbackLastPage) {
            pair = nativeFallbackLastPage->ClaimPair();
            if (pair != kFallbackDescriptorPairs) page = nativeFallbackLastPage;
        }
        if (!page) {
            page = std::make_shared<FallbackDescriptorPage>();
            D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
            heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            heapDesc.NumDescriptors = kFallbackDescriptorPairs * 2u;
            heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            const HRESULT hr = nativeDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&page->heap));
            if (FAILED(hr)) return hr;
            page->cpuStart = page->heap->GetCPUDescriptorHandleForHeapStart();
            page->gpuStart = page->heap->GetGPUDescriptorHandleForHeapStart();
            if (recordingLifetime) {
                fallbackDescriptorPages.push_back(page);
            } else {
                nativeFallbackLastPage = page;
            }
            pair = page->ClaimPair();
        }

        ComPtr<FallbackDispatchBinding> binding;
        // Only wrapped recordings can outlive the shim context. The raw path
        // owns a permanent descriptor pair and retains an internal scratch
        // resource if present. Its application-owned textures stay unretained.
        binding.Attach(new (std::nothrow) FallbackDispatchBinding(
            page, pair,
            recordingLifetime ? computeRootSig.Get() : nullptr,
            recordingLifetime ? pso : nullptr,
            recordingLifetime ? srcColor : nullptr,
            recordingLifetime || dstUavTarget != finalOutput ? dstUavTarget : nullptr,
            recordingLifetime ? finalOutput : nullptr));
        if (!binding) {
            page->ReleasePair(pair);
            return E_OUTOFMEMORY;
        }
        if (recordingLifetime) {
            const HRESULT hr = recordingLifetime->RetainExternalRecordingObject(binding.Get());
            if (FAILED(hr)) return hr;
        } else {
            nativeFallbackBindings.emplace(nativeKey, binding);
        }

        const D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = binding->CpuStart(fallbackDescInc);
        const D3D12_CPU_DESCRIPTOR_HANDLE uavCpu{srvCpu.ptr + fallbackDescInc};
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = srvFormat;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MipLevels = 1u;
        nativeDevice->CreateShaderResourceView(srcColor, &srvDesc, srvCpu);

        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format = uavFormat;
        uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        uavDesc.Texture2D.MipSlice = 0u;
        nativeDevice->CreateUnorderedAccessView(dstUavTarget, nullptr, &uavDesc, uavCpu);
        out = std::move(binding);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }

    HRESULT RecordFallbackUpscaleLocked(
        ID3D12GraphicsCommandList* cmdList,
        IScarlettExternalRecordingLifetime* recordingLifetime,
        ID3D12Resource* srcColor,
        const D3D12_RESOURCE_DESC& srcDesc, DXGI_FORMAT srcViewFormat,
        D3D12_RESOURCE_STATES srcRestingState,
        ID3D12Resource* dstUavTarget,
        const D3D12_RESOURCE_DESC& dstDesc,
        D3D12_RESOURCE_STATES dstRestingState,
        ID3D12Resource* finalOutput,
        uint32_t renderW,
        uint32_t renderH,
        uint32_t outputW,
        uint32_t outputH,
        bool enableSharpening,
        float sharpness,
        bool emitTrailingUavBarrier) noexcept
    {
        static const auto shader = CompileFfxComputeShader(
            kFallbackUpscaleHlsl, sizeof(kFallbackUpscaleHlsl) - 1u, "ffx_xbox_fallback.hlsl");
        if (!cmdList || !srcColor || !dstUavTarget || !EnsureComputePipelineLocked(fallbackPso, shader.Get())) {
            return E_NOTIMPL;
        }

        ComPtr<FallbackDispatchBinding> binding;
        const HRESULT bindingHr = AcquireComputeBindingLocked(
            recordingLifetime, fallbackPso.Get(), srcColor, srcViewFormat,
            dstUavTarget, ResolveUavCompatibleFormat(dstDesc.Format), finalOutput, binding);
        if (FAILED(bindingHr)) return bindingHr;

        std::array<D3D12_RESOURCE_BARRIER, 2> enterBarriers{};
        UINT enterCount = 0u;
        if (!IsD3D12StateComputeReadable(srcRestingState)) {
            enterBarriers[enterCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            enterBarriers[enterCount].Transition = {
                srcColor, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                srcRestingState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            };
            ++enterCount;
        }
        if (dstRestingState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            enterBarriers[enterCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            enterBarriers[enterCount].Transition = {
                dstUavTarget, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                dstRestingState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            };
            ++enterCount;
        }
        if (enterCount > 0u) {
            cmdList->ResourceBarrier(enterCount, enterBarriers.data());
        }

        uint32_t sharpBits = 0u;
        const float clampedSharp = std::isfinite(sharpness) ? std::clamp(sharpness, 0.0f, 1.0f) : 0.0f;
        std::memcpy(&sharpBits, &clampedSharp, sizeof(sharpBits));
        const uint32_t consts[8] = {
            renderW,
            renderH,
            outputW,
            outputH,
            sharpBits,
            enableSharpening ? 1u : 0u,
            static_cast<uint32_t>(srcDesc.Width),
            srcDesc.Height,
        };

        ID3D12DescriptorHeap* heaps[] = {binding->Heap()};
        cmdList->SetDescriptorHeaps(1u, heaps);
        cmdList->SetComputeRootSignature(computeRootSig.Get());
        cmdList->SetPipelineState(fallbackPso.Get());
        cmdList->SetComputeRoot32BitConstants(0u, 8u, consts, 0u);
        cmdList->SetComputeRootDescriptorTable(1u, binding->GpuStart(fallbackDescInc));
        cmdList->Dispatch((outputW + 7u) / 8u, (outputH + 7u) / 8u, 1u);

        if (emitTrailingUavBarrier) {
            D3D12_RESOURCE_BARRIER uavBarrier{};
            uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavBarrier.UAV.pResource = dstUavTarget;
            cmdList->ResourceBarrier(1u, &uavBarrier);
        }

        if (enterCount > 0u) {
            for (UINT i = 0u; i < enterCount; ++i) {
                std::swap(enterBarriers[i].Transition.StateBefore, enterBarriers[i].Transition.StateAfter);
            }
            cmdList->ResourceBarrier(enterCount, enterBarriers.data());
        }
        return S_OK;
    }

    HRESULT UnpackInputLocked(ID3D12GraphicsCommandList* cmdList,
                              IScarlettExternalRecordingLifetime* recordingLifetime,
                              pc_compat::IScarlettExternalPassResourceScope* resourceScope,
                              ID3D12Resource* source, const D3D12_RESOURCE_DESC& desc,
                              D3D12_RESOURCE_STATES sourceState, bool packedHdr,
                              InputScratch& scratch) noexcept
    {
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1u ||
            (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) {
            return E_INVALIDARG;
        }
        auto& pso = packedHdr ? hdrUnpackPso : depthUnpackPso;
        if (!EnsureComputePipelineLocked(pso, GetInputUnpackShader(packedHdr))) return E_NOTIMPL;

        const auto width = static_cast<UINT>(desc.Width);
        const auto height = desc.Height;
        constexpr auto readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const auto outputFormat = packedHdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R32_FLOAT;
        if (!EnsureUpscalerTextureLocked(scratch.texture, scratch.desc, width, height, outputFormat, readState)) {
            return E_OUTOFMEMORY;
        }

        ComPtr<FallbackDispatchBinding> binding;
        // Sample D24 as normalized depth and unpack RGB9E5 numerically using its R32_UINT view.
        // Neither source can be handed to the SDK using only its native DXGI description.
        const auto inputFormat = packedHdr ? DXGI_FORMAT_R32_UINT : ResolveSrvCompatibleFormat(desc.Format);
        HRESULT hr = AcquireComputeBindingLocked(
            recordingLifetime, pso.Get(), source, inputFormat,
            scratch.texture.Get(), outputFormat, nullptr, binding);
        if (FAILED(hr)) return hr;

        const pc_compat::ExternalPassResourceBinding sourceBinding{
            source, 0u, readState, sourceState, FALSE,
        };
        if (resourceScope) {
            hr = resourceScope->BeginExternalPassResources(1u, &sourceBinding);
            if (FAILED(hr)) return hr;
        }

        std::array<D3D12_RESOURCE_BARRIER, 2u> barriers{};
        UINT count = 1u;
        barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[0].Transition = {scratch.texture.Get(), 0u, readState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        if (!resourceScope && !IsD3D12StateComputeReadable(sourceState)) {
            barriers[count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[count++].Transition = {source, 0u, sourceState, readState};
        }
        cmdList->ResourceBarrier(count, barriers.data());

        ID3D12DescriptorHeap* heaps[] = {binding->Heap()};
        const UINT constants[] = {width, height};
        cmdList->SetDescriptorHeaps(1u, heaps);
        cmdList->SetComputeRootSignature(computeRootSig.Get());
        cmdList->SetPipelineState(pso.Get());
        cmdList->SetComputeRoot32BitConstants(0u, _countof(constants), constants, 0u);
        cmdList->SetComputeRootDescriptorTable(1u, binding->GpuStart(fallbackDescInc));
        cmdList->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);

        // The UAV-to-SRV transition makes the unpack visible to the SDK dispatch.
        for (UINT i = 0; i != count; ++i) {
            std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
        }
        cmdList->ResourceBarrier(count, barriers.data());
        return resourceScope ? resourceScope->EndExternalPassResources() : S_OK;
    }
};

ShimUpscaleContext* UnwrapShimContext(ffxContext* context) noexcept
{
    if (!context || !*context) {
        return nullptr;
    }
    auto* ctx = static_cast<ShimUpscaleContext*>(*context);
    if (ctx->magic != ShimUpscaleContext::kMagic) {
        return nullptr;
    }
    return ctx;
}

bool IsValidPcProviderVersionId(const PcFfxRuntime* rt, ID3D12Device* nativeDevice, uint64_t versionId) noexcept
{
    if (!rt || !rt->IsReady() || versionId == 0u) {
        return false;
    }
    uint64_t count = 0u;
    ffxQueryDescGetVersions qCount{};
    qCount.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    qCount.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    qCount.device = nativeDevice;
    qCount.outputCount = &count;
    if (rt->ffx.Query(nullptr, &qCount.header) != FFX_API_RETURN_OK || count == 0u) {
        return false;
    }
    std::array<uint64_t, 32> ids{};
    const uint64_t clamped = std::min<uint64_t>(count, ids.size());
    uint64_t outCount = clamped;
    ffxQueryDescGetVersions qList{};
    qList.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    qList.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    qList.device = nativeDevice;
    qList.outputCount = &outCount;
    qList.versionIds = ids.data();
    if (rt->ffx.Query(nullptr, &qList.header) != FFX_API_RETURN_OK) {
        return false;
    }
    for (uint64_t i = 0u; i < std::min(outCount, clamped); ++i) {
        if (ids[static_cast<size_t>(i)] == versionId) {
            return true;
        }
    }
    return false;
}

} // namespace

// ---------------------------------------------------------------------------
// Public Shim Implementations
// ---------------------------------------------------------------------------

ffxReturnCode_t ShimFfxCreateContext(
    ffxContext* context,
    ffxCreateContextDescHeader* desc,
    const ffxAllocationCallbacks* memCb) noexcept
{
    if (!context || !desc) {
        g_telemetry.createFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "create_param");
        MaybeFlushTelemetryFile(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    *context = nullptr;

    const ffxCreateContextDescUpscale* srcUpscale = nullptr;
    void* rawDevicePtr = nullptr;
    bool sawBackendDesc = false;
    bool hasOverrideVersion = false;
    bool hasXboxVersion = false;
    uint64_t overrideVersionId = 0u;
    uint32_t xboxUpscaleApiVersion = 0u;
    auto failCreate = [](ffxReturnCode_t code, const char* stage) noexcept {
        g_telemetry.createFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(code, stage);
        MaybeFlushTelemetryFile(true);
        return code;
    };

    const ffxApiHeader* node = desc;
    uint32_t steps = 0;
    for (; node && steps < kMaxChainNodes; ++steps, node = node->pNext) {
        switch (node->type) {
        case FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE:
            if (srcUpscale) return failCreate(FFX_API_RETURN_ERROR_PARAMETER, "create_duplicate_upscale");
            srcUpscale = reinterpret_cast<const ffxCreateContextDescUpscale*>(node);
            break;
        case FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12:
        case kFfxApiCreateContextDescTypeBackendDx12Xbox: {
            if (sawBackendDesc) return failCreate(FFX_API_RETURN_ERROR_PARAMETER, "create_duplicate_backend");
            const auto* backend = reinterpret_cast<const ffxCreateBackendDX12Desc*>(node);
            rawDevicePtr = backend->device;
            sawBackendDesc = true;
            break;
        }
        case FFX_API_DESC_TYPE_OVERRIDE_VERSION: {
            if (hasOverrideVersion) return failCreate(FFX_API_RETURN_ERROR_PARAMETER, "create_duplicate_override");
            const auto* ov = reinterpret_cast<const ffxOverrideVersion*>(node);
            hasOverrideVersion = true;
            overrideVersionId = ov->versionId;
            break;
        }
        case kFfxApiCreateContextDescTypeUpscaleVersion: {
            if (hasXboxVersion) return failCreate(FFX_API_RETURN_ERROR_PARAMETER, "create_duplicate_xbox_version");
            const auto* ver = reinterpret_cast<const FfxCreateContextDescUpscaleVersion*>(node);
            xboxUpscaleApiVersion = ver->version;
            hasXboxVersion = true;
            g_telemetry.strippedXboxDescs.fetch_add(1u, std::memory_order_relaxed);
            break;
        }
        default:
            return failCreate(FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE, "create_unknown_desc");
        }
    }
    if (node) return failCreate(FFX_API_RETURN_ERROR_PARAMETER, "create_chain_limit");
    if (memCb && (!memCb->alloc || !memCb->dealloc))
        return failCreate(FFX_API_RETURN_ERROR_PARAMETER, "create_allocator");

    if (!srcUpscale) {
        g_telemetry.createFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE, "create_no_upscale_desc");
        MaybeFlushTelemetryFile(true);
        return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
    if (!sawBackendDesc || !rawDevicePtr ||
        srcUpscale->maxRenderSize.width == 0u || srcUpscale->maxRenderSize.height == 0u ||
        srcUpscale->maxUpscaleSize.width == 0u || srcUpscale->maxUpscaleSize.height == 0u) {
        g_telemetry.createFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "create_backend_param");
        MaybeFlushTelemetryFile(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    EnsureFfxTitleHooksLoadedOutsideDllMain();
    ComPtr<ID3D12Device> nativeDevice;
    bool wasWrappedDevice = false;
    if (!pc_compat::UnwrapScarlettNativeDevice(rawDevicePtr, nativeDevice, &wasWrappedDevice) || !nativeDevice) {
        TracePrintf("[pc_compat][ffx_xbox] Failed to unwrap ID3D12Device* %p\n", rawDevicePtr);
        g_telemetry.createFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "create_unwrap_device");
        MaybeFlushTelemetryFile(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    if (wasWrappedDevice) {
        g_telemetry.unwrappedDevices.fetch_add(1u, std::memory_order_relaxed);
    }

    auto* wrapper = new (std::nothrow) ShimUpscaleContext();
    if (!wrapper) {
        g_telemetry.createFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_MEMORY, "create_oom");
        MaybeFlushTelemetryFile(true);
        return FFX_API_RETURN_ERROR_MEMORY;
    }

    wrapper->runtime = GetPcFfxRuntime();
    wrapper->nativeDevice = nativeDevice;
    // The accounting object belongs to d3d12_xs, not this DLL's copy of its headers.
    if (wasWrappedDevice) {
        if (const HMODULE d3d12Xs = ::GetModuleHandleW(L"d3d12_xs.dll")) {
            const auto tag = reinterpret_cast<PfnBoxPcXsTagUpscalerResourceV1>(
                ::GetProcAddress(d3d12Xs, "BoxPcXsTagUpscalerResourceV1"));
            if (tag && pc_compat::PinModuleContainingAddress(reinterpret_cast<const void*>(tag))) {
                wrapper->tagUpscalerResource = tag;
            }
        }
    }
    wrapper->maxRenderWidth = srcUpscale->maxRenderSize.width;
    wrapper->maxRenderHeight = srcUpscale->maxRenderSize.height;
    wrapper->maxUpscaleWidth = srcUpscale->maxUpscaleSize.width;
    wrapper->maxUpscaleHeight = srcUpscale->maxUpscaleSize.height;
    wrapper->pcMaxRenderWidth = std::min(srcUpscale->maxRenderSize.width, srcUpscale->maxUpscaleSize.width);
    wrapper->pcMaxRenderHeight = std::min(srcUpscale->maxRenderSize.height, srcUpscale->maxUpscaleSize.height);
    uint32_t effectiveCreateFlags = srcUpscale->flags & kFfxApiUpscaleCreateFlagsPcMask;
    if (IsFfxDisableAutoExposureEnabled()) {
        effectiveCreateFlags &= ~static_cast<uint32_t>(FFX_UPSCALE_ENABLE_AUTO_EXPOSURE);
    }
    if (IsFfxDebugCheckEnabled()) {
        effectiveCreateFlags |= static_cast<uint32_t>(FFX_UPSCALE_ENABLE_DEBUG_CHECKING);
    }
    wrapper->createFlags = effectiveCreateFlags;
    wrapper->passProbeEnabled = ResolvePassProbeLogPath(wrapper->passProbeLogPath);
    g_telemetry.lastRawCreateFlags.store(srcUpscale->flags, std::memory_order_relaxed);
    g_telemetry.lastCreateFlags.store(wrapper->createFlags, std::memory_order_relaxed);
    InitializeFsrControlConfig();
    RecordBootRenderResolutionBounds(
        wrapper->maxRenderWidth, wrapper->maxRenderHeight,
        wrapper->maxUpscaleWidth, wrapper->maxUpscaleHeight);
    if (memCb && !wasWrappedDevice) {
        wrapper->createdWithMemCb = true;
        wrapper->savedMemCb = *memCb;
    }

    const bool forceFallback = IsForceFallbackEnabled();
    const bool isWarpAdapter = IsSoftwareWarpAdapter(nativeDevice.Get());
    const bool deviceSupportsPcFsr3 = DeviceSupportsPcFsr3(nativeDevice.Get());
    // Fallback mode is strictly gated to explicit forceFallback, WARP software
    // adapters, or GPUs lacking PC FSR 3.1.4 hardware prerequisites. Production
    // HW GPUs must never silently fall back if amd_fidelityfx_dx12.dll fails.
    const bool fallbackAllowed = forceFallback || isWarpAdapter || !deviceSupportsPcFsr3;
    wrapper->isWarpAdapter = isWarpAdapter;
    wrapper->fallbackAllowed = fallbackAllowed;

    const bool canTryPcSdk =
        wrapper->runtime != nullptr &&
        wrapper->runtime->IsReady() &&
        !forceFallback &&
        deviceSupportsPcFsr3;

    if (canTryPcSdk) {
        auto& pcBackend = wrapper->pcBackendDesc;
        pcBackend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        pcBackend.header.pNext = nullptr;
        pcBackend.device = nativeDevice.Get();

        auto& pcOverride = wrapper->pcOverrideDesc;
        if (hasOverrideVersion &&
            IsValidPcProviderVersionId(wrapper->runtime, nativeDevice.Get(), overrideVersionId)) {
            pcOverride.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
            pcOverride.header.pNext = nullptr;
            pcOverride.versionId = overrideVersionId;
            pcBackend.header.pNext = &pcOverride.header;
        }

        auto& pcUpscale = wrapper->pcCreateDesc;
        pcUpscale.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        pcUpscale.header.pNext = &pcBackend.header;
        pcUpscale.flags = wrapper->createFlags;
        pcUpscale.maxUpscaleSize = srcUpscale->maxUpscaleSize;
        pcUpscale.maxRenderSize.width = wrapper->pcMaxRenderWidth;
        pcUpscale.maxRenderSize.height = wrapper->pcMaxRenderHeight;
        // Wrapped SDK state can outlive the public guest handle and its callbacks.
        // Keep the SDK allocator and diagnostics PC-owned when using the wrapped device.
        wrapper->usesGuestMessageCallback = !wasWrappedDevice && srcUpscale->fpMessage;
        pcUpscale.fpMessage = wrapper->usesGuestMessageCallback
            ? srcUpscale->fpMessage : &ShimFfxMessageCallback;

        ffxContext pcCtx = nullptr;
        const ffxReturnCode_t rc = wrapper->runtime->ffx.CreateContext(
            &pcCtx,
            &pcUpscale.header,
            wrapper->createdWithMemCb ? &wrapper->savedMemCb : nullptr);
        if (rc == FFX_API_RETURN_OK && pcCtx != nullptr) {
            wrapper->pcContext = pcCtx;
            wrapper->fallbackMode = false;

            ffxQueryGetProviderVersion prov{};
            prov.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
            if (wrapper->runtime->ffx.Query(&wrapper->pcContext, &prov.header) == FFX_API_RETURN_OK) {
                wrapper->negotiatedVersionId = prov.versionId;
                if (prov.versionName && prov.versionName[0] != '\0') {
                    wrapper->providerVersionName = prov.versionName;
                }
            }

            g_telemetry.createSdkOk.fetch_add(1u, std::memory_order_relaxed);
            g_telemetry.lastRenderW.store(wrapper->maxRenderWidth, std::memory_order_relaxed);
            g_telemetry.lastRenderH.store(wrapper->maxRenderHeight, std::memory_order_relaxed);
            g_telemetry.lastDisplayW.store(wrapper->maxUpscaleWidth, std::memory_order_relaxed);
            g_telemetry.lastDisplayH.store(wrapper->maxUpscaleHeight, std::memory_order_relaxed);
            UpdateProviderSnapshot(
                wrapper->providerVersionName.c_str(),
                wrapper->runtime ? wrapper->runtime->loadedPath : std::wstring{});
            MaybeFlushTelemetryFile(true);
            TracePrintf(
                "[pc_compat][ffx_xbox] ffxCreateContext PC SDK OK (%ux%u -> %ux%u, flags=0x%X->0x%X, xboxApiVer=0x%X, provider=%s)\n",
                wrapper->maxRenderWidth, wrapper->maxRenderHeight,
                wrapper->maxUpscaleWidth, wrapper->maxUpscaleHeight,
                srcUpscale->flags, wrapper->createFlags,
                xboxUpscaleApiVersion,
                wrapper->providerVersionName.c_str());

            *context = wrapper;
            return FFX_API_RETURN_OK;
        }

        const ffxReturnCode_t errCode =
            (rc != FFX_API_RETURN_OK) ? rc : FFX_API_RETURN_ERROR_RUNTIME_ERROR;
        if (!fallbackAllowed) {
            TracePrintf(
                "[pc_compat][ffx_xbox] PC ffxCreateContext failed rc=%u (%ux%u -> %ux%u) on HW GPU; fallback disabled in production.\n",
                static_cast<unsigned>(errCode),
                wrapper->maxRenderWidth, wrapper->maxRenderHeight,
                wrapper->maxUpscaleWidth, wrapper->maxUpscaleHeight);
            delete wrapper;
            return failCreate(errCode, "create_pc_sdk");
        }
        RecordTelemetryError(errCode, "create_pc_sdk");
        TracePrintf(
            "[pc_compat][ffx_xbox] PC ffxCreateContext returned rc=%u (%ux%u -> %ux%u); activating fallback mode (warp=%d).\n",
            static_cast<unsigned>(errCode),
            wrapper->maxRenderWidth, wrapper->maxRenderHeight,
            wrapper->maxUpscaleWidth, wrapper->maxUpscaleHeight,
            isWarpAdapter ? 1 : 0);
    } else if (!fallbackAllowed) {
        TracePrintf(
            "[pc_compat][ffx_xbox] PC amd_fidelityfx_dx12.dll unavailable on HW GPU (%ux%u -> %ux%u); fallback disabled in production.\n",
            wrapper->maxRenderWidth, wrapper->maxRenderHeight,
            wrapper->maxUpscaleWidth, wrapper->maxUpscaleHeight);
        delete wrapper;
        return failCreate(FFX_API_RETURN_NO_PROVIDER, "create_no_pc_sdk");
    }

    // Explicitly gated fallback mode (forceFallback, WARP adapter, or GPU lacking SM 6.2 / TypedUAVLoad)
    wrapper->fallbackMode = true;
    g_telemetry.createFallbackOk.fetch_add(1u, std::memory_order_relaxed);
    g_telemetry.lastRenderW.store(wrapper->maxRenderWidth, std::memory_order_relaxed);
    g_telemetry.lastRenderH.store(wrapper->maxRenderHeight, std::memory_order_relaxed);
    g_telemetry.lastDisplayW.store(wrapper->maxUpscaleWidth, std::memory_order_relaxed);
    g_telemetry.lastDisplayH.store(wrapper->maxUpscaleHeight, std::memory_order_relaxed);
    UpdateProviderSnapshot(
        wrapper->providerVersionName.c_str(),
        wrapper->runtime ? wrapper->runtime->loadedPath : std::wstring{});
    MaybeFlushTelemetryFile(true);
    TracePrintf(
        "[pc_compat][ffx_xbox] ffxCreateContext fallback mode (%ux%u -> %ux%u, xboxApiVer=0x%X)\n",
        wrapper->maxRenderWidth, wrapper->maxRenderHeight,
        wrapper->maxUpscaleWidth, wrapper->maxUpscaleHeight,
        xboxUpscaleApiVersion);
    *context = wrapper;
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ShimFfxDestroyContext(
    ffxContext* context,
    const ffxAllocationCallbacks* memCb) noexcept
{
    ShimUpscaleContext* ctx = UnwrapShimContext(context);
    if (!ctx) {
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "destroy_param");
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    ctx->magic = 0ull;
    *context = nullptr;
    // Wrapped recordings (including a replayable closed list) now own all outstanding
    // references. A synchronous last release reports errors to the caller as before.
    ffxReturnCode_t rc = FFX_API_RETURN_OK;
    ctx->ReleaseContext(&rc, memCb);
    g_telemetry.destroyOk.fetch_add(1u, std::memory_order_relaxed);
    MaybeFlushTelemetryFile(true);
    return rc;
}

namespace {

ffxReturnCode_t ShimFfxConfigureImpl(
    ffxContext* context,
    const ffxConfigureDescHeader* desc) noexcept
{
    if (!desc) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    EnsureFfxTitleHooksLoadedOutsideDllMain();

    // pc_compat F1 control panel / runtime configuration descriptor
    if (desc->type == kFfxApiConfigureDescTypePcCompatControl) {
        const auto* ctrl = reinterpret_cast<const FfxConfigureDescPcCompatControl*>(desc);
        if (!ApplyControlUpdate(*ctrl)) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        MaybeFlushTelemetryFile(true);
        return FFX_API_RETURN_OK;
    }

    // pc_compat live internal resolution scale descriptor
    if (desc->type == kFfxApiConfigureDescTypePcCompatResScale) {
        auto* cfg = const_cast<FfxConfigureDescPcCompatResScale*>(
            reinterpret_cast<const FfxConfigureDescPcCompatResScale*>(desc));
        if (cfg->structSize < sizeof(FfxConfigureDescPcCompatResScale)) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        bool ok = false;
        if (cfg->useQualityMode != 0u) {
            if (cfg->qualityPreset > static_cast<uint32_t>(FsrQualityPreset::UltraPerformance)) {
                return FFX_API_RETURN_ERROR_PARAMETER;
            }
            ok = ApplyGameQualityPresetLive(
                static_cast<FsrQualityPreset>(cfg->qualityPreset),
                cfg->persistConfig != 0u,
                &cfg->outState);
        } else {
            ok = ApplyGameResolutionScaleLive(
                cfg->renderScale,
                cfg->persistConfig != 0u,
                &cfg->outState);
        }
        if (!ok) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        MaybeFlushTelemetryFile(true);
        return FFX_API_RETURN_OK;
    }

    // Global debug configuration must report the actual provider result.
    if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1 ||
        desc->type == kFfxApiConfigureDescTypeGlobalDebug2) {
        const PcFfxRuntime* rt = GetPcFfxRuntime();
        if (!rt || !rt->IsReady()) {
            return FFX_API_RETURN_NO_PROVIDER;
        }
        if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1) {
            return rt->ffx.Configure(nullptr, desc);
        }
        const auto* dbg2 = reinterpret_cast<const FfxConfigureDescGlobalDebug2*>(desc);
        ffxConfigureDescGlobalDebug1 dbg1{};
        dbg1.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1;
        dbg1.fpMessage = dbg2->fpMessage;
        dbg1.debugLevel = dbg2->debugLevel;
        return rt->ffx.Configure(nullptr, &dbg1.header);
    }

    ShimUpscaleContext* ctx = UnwrapShimContext(context);
    if (!ctx) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE) {
        const auto* kv = reinterpret_cast<const ffxConfigureDescUpscaleKeyValue*>(desc);
        if (kv->key > FFX_API_CONFIGURE_UPSCALE_KEY_FMINDISOCCLUSIONACCUMULATION) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        if (ctx->fallbackMode || !ctx->pcContext || !ctx->runtime || !ctx->runtime->IsReady()) {
            return FFX_API_RETURN_NO_PROVIDER;
        }
        ffxConfigureDescUpscaleKeyValue cleanKv = *kv;
        cleanKv.header.pNext = nullptr;
        std::lock_guard<std::mutex> ctxLock(ctx->mutex);
        return ctx->runtime->ffx.Configure(&ctx->pcContext, &cleanKv.header);
    }

    if (!ctx->fallbackMode && ctx->pcContext != nullptr && ctx->runtime && ctx->runtime->IsReady()) {
        std::lock_guard<std::mutex> ctxLock(ctx->mutex);
        return ctx->runtime->ffx.Configure(&ctx->pcContext, desc);
    }
    return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
}

ffxReturnCode_t ShimFfxQueryImpl(
    ffxContext* context,
    ffxQueryDescHeader* desc) noexcept
{
    if (!desc) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    ShimUpscaleContext* ctx = context ? UnwrapShimContext(context) : nullptr;
    if (context && !ctx) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    const PcFfxRuntime* rt = ctx ? ctx->runtime : GetPcFfxRuntime();
    ffxContext* pcCtxPtr = (ctx && !ctx->fallbackMode && ctx->pcContext != nullptr) ? &ctx->pcContext : nullptr;
    auto forwardQuery = [ctx, rt, pcCtxPtr](ffxQueryDescHeader* hdr) noexcept -> ffxReturnCode_t {
        if (pcCtxPtr) {
            std::lock_guard<std::mutex> ctxLock(ctx->mutex);
            return rt->ffx.Query(pcCtxPtr, hdr);
        }
        return rt->ffx.Query(nullptr, hdr);
    };

    EnsureFfxTitleHooksLoadedOutsideDllMain();
    switch (desc->type) {
    case kFfxApiQueryDescTypePcCompatStatus: {
        auto* st = reinterpret_cast<FfxQueryDescPcCompatStatus*>(desc);
        if (st->structSize < sizeof(FfxQueryDescPcCompatStatus)) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        ProbePcSdkProviderSnapshotIfUnset();
        const FsrRuntimeConfigSnapshot cfg = GetFsrRuntimeConfigSnapshot();
        st->attached = g_telemetry.attached.load(std::memory_order_relaxed);
        st->gameHookInstalled = IsGameFsrSelectionHookInstalled() ? 1u : 0u;
        st->configuredMode = static_cast<uint32_t>(cfg.mode);
        st->configuredQuality = static_cast<uint32_t>(cfg.quality);
        st->bootQuality = static_cast<uint32_t>(cfg.bootQuality);
        st->qualityRestartRequired =
            (cfg.bootQualityLocked && cfg.quality != cfg.bootQuality) ? 1u : 0u;
        st->forceFallback = cfg.forceFallback ? 1u : 0u;
        st->sharpnessOverride = cfg.sharpnessOverride;
        st->renderWidth = g_telemetry.lastRenderW.load(std::memory_order_relaxed);
        st->renderHeight = g_telemetry.lastRenderH.load(std::memory_order_relaxed);
        st->displayWidth = g_telemetry.lastDisplayW.load(std::memory_order_relaxed);
        st->displayHeight = g_telemetry.lastDisplayH.load(std::memory_order_relaxed);
        st->lastError = g_telemetry.lastError.load(std::memory_order_relaxed);
        st->createSdkOk = g_telemetry.createSdkOk.load(std::memory_order_relaxed);
        st->createFallbackOk = g_telemetry.createFallbackOk.load(std::memory_order_relaxed);
        st->createFail = g_telemetry.createFail.load(std::memory_order_relaxed);
        st->queryOk = g_telemetry.queryOk.load(std::memory_order_relaxed);
        st->dispatchSdkOk = g_telemetry.dispatchSdkOk.load(std::memory_order_relaxed);
        st->dispatchFallbackOk = g_telemetry.dispatchFallbackOk.load(std::memory_order_relaxed);
        st->dispatchBypassOk = g_telemetry.dispatchBypassOk.load(std::memory_order_relaxed);
        st->dispatchFail = g_telemetry.dispatchFail.load(std::memory_order_relaxed);
        const char* failStage = g_telemetry.lastFailStage.load(std::memory_order_relaxed);
        std::snprintf(st->lastFailStage, sizeof(st->lastFailStage), "%s",
                      (failStage && failStage[0] != '\0') ? failStage : "none");
        ReadProviderSnapshot(st->providerName, st->dllPath);
        CopyConfigPathUtf8(st->configPath, sizeof(st->configPath));
        return FFX_API_RETURN_OK;
    }

    case kFfxApiQueryDescTypePcCompatResScale: {
        auto* q = reinterpret_cast<FfxQueryDescPcCompatResScale*>(desc);
        if (q->state.structSize != 0u &&
            q->state.structSize < sizeof(PcCompatFfxResolutionState)) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        if (!QueryGameResolutionScaleState(q->state)) {
            return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
        }
        return FFX_API_RETURN_OK;
    }

    case FFX_API_QUERY_DESC_TYPE_GET_VERSIONS: {
        auto* q = reinterpret_cast<ffxQueryDescGetVersions*>(desc);
        if (!q->outputCount) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }

        ComPtr<ID3D12Device> nativeDev;
        void* queryDevice = q->device;
        if (queryDevice) {
            bool wrapped = false;
            if (pc_compat::UnwrapScarlettNativeDevice(queryDevice, nativeDev, &wrapped) && nativeDev) {
                queryDevice = nativeDev.Get();
                if (wrapped) {
                    g_telemetry.unwrappedDevices.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        }

        const bool forceFallback = IsForceFallbackEnabled();
        const bool isWarp = nativeDev ? IsSoftwareWarpAdapter(nativeDev.Get()) : false;
        const bool supportsPc = !nativeDev || DeviceSupportsPcFsr3(nativeDev.Get());
        const bool fallbackAllowed = forceFallback || isWarp || !supportsPc;

        if (!forceFallback && rt && rt->IsReady() && supportsPc) {
            ffxQueryDescGetVersions pcQ = *q;
            pcQ.header.pNext = nullptr;
            pcQ.device = queryDevice;
            const uint64_t inputCap = *q->outputCount;
            const ffxReturnCode_t rc = rt->ffx.Query(nullptr, &pcQ.header);
            if (rc == FFX_API_RETURN_OK && *q->outputCount > 0u) {
                return FFX_API_RETURN_OK;
            }
            *q->outputCount = inputCap;
        }

        // Fallback single version entry is strictly gated to forceFallback / WARP / unsupported GPUs
        if (fallbackAllowed &&
            (q->createDescType == FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE || q->createDescType == 0u)) {
            const uint64_t cap = *q->outputCount;
            if (cap == 0u || (!q->versionIds && !q->versionNames)) {
                *q->outputCount = 1u;
                return FFX_API_RETURN_OK;
            }
            if (q->versionIds) {
                q->versionIds[0] = kFallbackProviderVersionId;
            }
            if (q->versionNames) {
                q->versionNames[0] = kFallbackProviderVersionName;
            }
            *q->outputCount = 1u;
            return FFX_API_RETURN_OK;
        }
        *q->outputCount = 0u;
        return FFX_API_RETURN_NO_PROVIDER;
    }

    case FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION: {
        auto* q = reinterpret_cast<ffxQueryGetProviderVersion*>(desc);
        if (!ctx) {
            q->versionId = 0u;
            q->versionName = nullptr;
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        if (pcCtxPtr && rt && rt->IsReady()) {
            ffxQueryGetProviderVersion pcQ{};
            pcQ.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
            const ffxReturnCode_t rc = forwardQuery(&pcQ.header);
            if (rc == FFX_API_RETURN_OK) {
                q->versionId = pcQ.versionId;
                q->versionName = pcQ.versionName;
                return FFX_API_RETURN_OK;
            }
        }
        q->versionId = ctx->negotiatedVersionId;
        q->versionName = ctx->providerVersionName.c_str();
        return FFX_API_RETURN_OK;
    }

    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETUPSCALERATIOFROMQUALITYMODE: {
        auto* q = reinterpret_cast<ffxQueryDescUpscaleGetUpscaleRatioFromQualityMode*>(desc);
        if (!q->pOutUpscaleRatio) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        if (rt && rt->IsReady()) {
            ffxQueryDescUpscaleGetUpscaleRatioFromQualityMode pcQ = *q;
            pcQ.header.pNext = nullptr;
            if (forwardQuery(&pcQ.header) == FFX_API_RETURN_OK) {
                return FFX_API_RETURN_OK;
            }
        }
        const float ratio = FallbackRatioFromQualityMode(q->qualityMode);
        if (ratio <= 0.0f) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        *q->pOutUpscaleRatio = ratio;
        return FFX_API_RETURN_OK;
    }

    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE: {
        auto* q = reinterpret_cast<ffxQueryDescUpscaleGetRenderResolutionFromQualityMode*>(desc);
        if (!q->pOutRenderWidth || !q->pOutRenderHeight) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        if (rt && rt->IsReady()) {
            ffxQueryDescUpscaleGetRenderResolutionFromQualityMode pcQ = *q;
            pcQ.header.pNext = nullptr;
            if (forwardQuery(&pcQ.header) == FFX_API_RETURN_OK) {
                return FFX_API_RETURN_OK;
            }
        }
        const float ratio = FallbackRatioFromQualityMode(q->qualityMode);
        if (ratio <= 0.0f) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        *q->pOutRenderWidth = static_cast<uint32_t>(static_cast<float>(q->displayWidth) / ratio);
        *q->pOutRenderHeight = static_cast<uint32_t>(static_cast<float>(q->displayHeight) / ratio);
        return FFX_API_RETURN_OK;
    }

    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT: {
        auto* q = reinterpret_cast<ffxQueryDescUpscaleGetJitterPhaseCount*>(desc);
        if (!q->pOutPhaseCount || q->renderWidth == 0u || q->displayWidth == 0u) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        if (rt && rt->IsReady()) {
            ffxQueryDescUpscaleGetJitterPhaseCount pcQ = *q;
            pcQ.header.pNext = nullptr;
            if (forwardQuery(&pcQ.header) == FFX_API_RETURN_OK) {
                return FFX_API_RETURN_OK;
            }
        }
        const float ratio = static_cast<float>(q->displayWidth) / static_cast<float>(q->renderWidth);
        *q->pOutPhaseCount = static_cast<int32_t>(std::ceil(8.0f * ratio * ratio));
        return FFX_API_RETURN_OK;
    }

    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET: {
        auto* q = reinterpret_cast<ffxQueryDescUpscaleGetJitterOffset*>(desc);
        if (!q->pOutX || !q->pOutY || q->phaseCount <= 0) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        if (rt && rt->IsReady()) {
            ffxQueryDescUpscaleGetJitterOffset pcQ = *q;
            pcQ.header.pNext = nullptr;
            if (forwardQuery(&pcQ.header) == FFX_API_RETURN_OK) {
                return FFX_API_RETURN_OK;
            }
        }
        const int32_t modIdx = ((q->index % q->phaseCount) + q->phaseCount) % q->phaseCount;
        const int32_t sampleIdx = modIdx + 1;
        *q->pOutX = HaltonSequence(sampleIdx, 2) - 0.5f;
        *q->pOutY = HaltonSequence(sampleIdx, 3) - 0.5f;
        return FFX_API_RETURN_OK;
    }

    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE: {
        auto* q = reinterpret_cast<ffxQueryDescUpscaleGetGPUMemoryUsage*>(desc);
        if (!q->gpuMemoryUsageUpscaler) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        if (pcCtxPtr && rt && rt->IsReady()) {
            ffxQueryDescUpscaleGetGPUMemoryUsage pcQ = *q;
            pcQ.header.pNext = nullptr;
            if (forwardQuery(&pcQ.header) == FFX_API_RETURN_OK) {
                return FFX_API_RETURN_OK;
            }
        }
        if (ctx) {
            q->gpuMemoryUsageUpscaler->totalUsageInBytes =
                EstimateUpscalerVramBytes(ctx->maxRenderWidth, ctx->maxRenderHeight,
                                          ctx->maxUpscaleWidth, ctx->maxUpscaleHeight);
            q->gpuMemoryUsageUpscaler->aliasableUsageInBytes = 0u;
            return FFX_API_RETURN_OK;
        }
        // The v1 descriptor has no dimensions or device without a context.
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    case kFfxApiQueryDescTypeUpscaleGetGpuMemoryUsageV2: {
        auto* q = reinterpret_cast<FfxQueryDescUpscaleGetGpuMemoryUsageV2*>(desc);
        if (!q->gpuMemoryUsageUpscaler) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        q->gpuMemoryUsageUpscaler->totalUsageInBytes =
            EstimateUpscalerVramBytes(q->maxRenderSize.width, q->maxRenderSize.height,
                                      q->maxUpscaleSize.width, q->maxUpscaleSize.height);
        q->gpuMemoryUsageUpscaler->aliasableUsageInBytes = 0u;
        return FFX_API_RETURN_OK;
    }

    case kFfxApiQueryDescTypeUpscaleXboxExtendedA: {
        // The Xbox extension layout is known, but its result semantics have
        // no verified PC provider mapping. Leave caller outputs untouched.
        return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }

    default:
        if (rt && rt->IsReady()) {
            return forwardQuery(desc);
        }
        return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
}

} // namespace

ffxReturnCode_t ShimFfxConfigure(
    ffxContext* context,
    const ffxConfigureDescHeader* desc) noexcept
{
    const ffxReturnCode_t rc = ShimFfxConfigureImpl(context, desc);
    if (rc == FFX_API_RETURN_OK) {
        g_telemetry.configureOk.fetch_add(1u, std::memory_order_relaxed);
    } else {
        RecordTelemetryError(rc, "configure");
    }
    return rc;
}

ffxReturnCode_t ShimFfxQuery(
    ffxContext* context,
    ffxQueryDescHeader* desc) noexcept
{
    const ffxReturnCode_t rc = ShimFfxQueryImpl(context, desc);
    if (rc == FFX_API_RETURN_OK) {
        g_telemetry.queryOk.fetch_add(1u, std::memory_order_relaxed);
        if (desc && desc->type != kFfxApiQueryDescTypePcCompatStatus) {
            const bool isFirstQuery = !g_telFile.firstQueryFlushed.exchange(true, std::memory_order_acq_rel);
            MaybeFlushTelemetryFile(isFirstQuery);
        }
    } else {
        RecordTelemetryError(rc, "query");
    }
    return rc;
}

namespace {

ffxReturnCode_t DispatchGenerateReactiveMask(
    ShimUpscaleContext* ctx,
    const ffxDispatchDescUpscaleGenerateReactiveMask* src) noexcept
{
    // Spatial fallback does not generate a reactive mask; do not claim GPU work.
    if (ctx->fallbackMode || !ctx->pcContext || !ctx->runtime || !ctx->runtime->IsReady()) {
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_NO_PROVIDER, "reactive_no_provider");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_NO_PROVIDER;
    }

    ComPtr<ID3D12GraphicsCommandList> nativeCmdList;
    bool wrappedCmd = false;
    if (!pc_compat::UnwrapScarlettNativeCommandList(src->commandList, nativeCmdList, &wrappedCmd) || !nativeCmdList) {
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "reactive_unwrap_cmd");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    if (wrappedCmd) {
        g_telemetry.unwrappedCmdLists.fetch_add(1u, std::memory_order_relaxed);
    }

    ComPtr<pc_compat::IScarlettExternalPassNotifier> notifier;
    ComPtr<pc_compat::IScarlettExternalPassResourceScope> resourceScope;
    ComPtr<IScarlettExternalRecordingLifetime> recordingLifetime;
    if (wrappedCmd) {
        pc_compat::QueryScarlettExternalPassNotifier(src->commandList, notifier);
        pc_compat::QueryScarlettExternalPassResourceScope(src->commandList, resourceScope);
        pc_compat::QueryScarlettExternalRecordingLifetime(src->commandList, recordingLifetime);
    }
    pc_compat::ScopedExternalNativeComputePass passScope(notifier.Get());
    const bool forceCommon = (notifier && notifier->UsesCommonRestingResourceState() != FALSE);

    ComPtr<ID3D12Resource> nativeOpaque;
    ComPtr<ID3D12Resource> nativePre;
    ComPtr<ID3D12Resource> nativeOut;
    bool w0 = false, w1 = false, w2 = false;
    if (!pc_compat::UnwrapScarlettNativeResource(src->colorOpaqueOnly.resource, nativeOpaque, &w0) ||
        !pc_compat::UnwrapScarlettNativeResource(src->colorPreUpscale.resource, nativePre, &w1) ||
        !pc_compat::UnwrapScarlettNativeResource(src->outReactive.resource, nativeOut, &w2)) {
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "reactive_unwrap_res");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    g_telemetry.unwrappedResources.fetch_add(
        static_cast<uint64_t>(w0) + static_cast<uint64_t>(w1) + static_cast<uint64_t>(w2),
        std::memory_order_relaxed);

    const uint32_t opaqueState = forceCommon
        ? FFX_API_RESOURCE_STATE_COMMON
        : (src->colorOpaqueOnly.state ? src->colorOpaqueOnly.state : FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t preState = forceCommon
        ? FFX_API_RESOURCE_STATE_COMMON
        : (src->colorPreUpscale.state ? src->colorPreUpscale.state : FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t outState = forceCommon
        ? FFX_API_RESOURCE_STATE_COMMON
        : (src->outReactive.state ? src->outReactive.state : FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);

    const auto opaqueDesc = nativeOpaque->GetDesc();
    const auto preDesc = nativePre->GetDesc();
    const auto outDesc = nativeOut->GetDesc();
    const bool unpackOpaque = NeedsPackedHdrUnpack(opaqueDesc.Format, src->colorOpaqueOnly.description.format);
    const bool unpackPre = NeedsPackedHdrUnpack(preDesc.Format, src->colorPreUpscale.description.format);

    ffxReturnCode_t rc = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    const char* failStage = "reactive_pc_sdk";
    uint32_t effOpaqueState = opaqueState;
    uint32_t effPreState = preState;
    uint32_t effOutState = outState;
    const uint64_t probeStartTicks = ctx->passProbeEnabled ? QueryQpcNow() : 0ull;
    {
        std::lock_guard<std::mutex> ctxLock(ctx->mutex);
        if (FAILED(ctx->RetainForPcDispatch(wrappedCmd, recordingLifetime.Get()))) {
            g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
            RecordTelemetryError(FFX_API_RETURN_ERROR_RUNTIME_ERROR, "reactive_context_lease");
            FlushAfterDispatch(true);
            return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
        }
        auto& opaqueScratch = ctx->packedColorInputs[0];
        const bool shareScratch = unpackOpaque && nativeOpaque.Get() == nativePre.Get();
        auto& preScratch = ctx->packedColorInputs[unpackOpaque && !shareScratch ? 1u : 0u];
        if ((unpackOpaque && FAILED(ctx->UnpackInputLocked(nativeCmdList.Get(), recordingLifetime.Get(),
                 resourceScope.Get(), nativeOpaque.Get(), opaqueDesc, FfxStateToD3D12State(opaqueState),
                 true, opaqueScratch))) ||
            (unpackPre && !shareScratch && FAILED(ctx->UnpackInputLocked(nativeCmdList.Get(), recordingLifetime.Get(),
                 resourceScope.Get(), nativePre.Get(), preDesc, FfxStateToD3D12State(preState),
                 true, preScratch)))) {
            g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
            RecordTelemetryError(FFX_API_RETURN_ERROR_RUNTIME_ERROR, "reactive_packed_hdr_unpack");
            FlushAfterDispatch(true);
            return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
        }
        std::array<pc_compat::ExternalPassResourceBinding, 3u> hostBindings{};
        UINT hostBindCount = 0u;
        if (!unpackOpaque) {
            hostBindings[hostBindCount++] = {
                nativeOpaque.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                FfxStateToD3D12State(opaqueState), FALSE,
            };
        }
        if (!unpackPre) {
            hostBindings[hostBindCount++] = {
                nativePre.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                FfxStateToD3D12State(preState), FALSE,
            };
        }
        hostBindings[hostBindCount++] = {
            nativeOut.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            FfxStateToD3D12State(outState), TRUE,
        };
        bool usingHostScope = false;
        bool scopeBeginFailed = false;
        if (resourceScope) {
            const HRESULT beginHr = resourceScope->BeginExternalPassResources(
                hostBindCount, hostBindings.data());
            if (SUCCEEDED(beginHr)) {
                usingHostScope = true;
            } else {
                scopeBeginFailed = true;
                rc = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                failStage = "reactive_scope_begin";
                TracePrintf("[pc_compat][ffx_xbox] reactive BeginExternalPassResources failed hr=0x%08X.\n",
                            static_cast<unsigned>(beginHr));
            }
        }

        if (!scopeBeginFailed) {
            ScopedFfxResourceStates stateGuard;
            if (usingHostScope) {
                effOpaqueState = FFX_API_RESOURCE_STATE_COMPUTE_READ;
                effPreState = FFX_API_RESOURCE_STATE_COMPUTE_READ;
                effOutState = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
            } else {
                effOpaqueState = unpackOpaque ? FFX_API_RESOURCE_STATE_COMPUTE_READ
                    : stateGuard.PrepareInput(nativeOpaque.Get(), opaqueState);
                effPreState = unpackPre ? FFX_API_RESOURCE_STATE_COMPUTE_READ
                    : stateGuard.PrepareInput(nativePre.Get(), preState);
                effOutState = stateGuard.PrepareUavOutput(nativeOut.Get(), outState, true);
            }

            ffxDispatchDescUpscaleGenerateReactiveMask pcDesc = *src;
            pcDesc.header.pNext = nullptr;
            pcDesc.commandList = nativeCmdList.Get();
            pcDesc.colorOpaqueOnly = BuildRefreshedFfxResourceFromDesc(
                unpackOpaque ? opaqueScratch.texture.Get() : nativeOpaque.Get(),
                unpackOpaque ? opaqueScratch.desc : opaqueDesc, effOpaqueState,
                false, false, src->colorOpaqueOnly.description.format);
            pcDesc.colorPreUpscale = BuildRefreshedFfxResourceFromDesc(
                unpackPre ? preScratch.texture.Get() : nativePre.Get(),
                unpackPre ? preScratch.desc : preDesc, effPreState,
                false, false, src->colorPreUpscale.description.format);
            pcDesc.outReactive = BuildRefreshedFfxResourceFromDesc(
                nativeOut.Get(), outDesc, effOutState, false, true, src->outReactive.description.format);

            if (!usingHostScope) {
                stateGuard.Enter(nativeCmdList.Get());
            }
            rc = ctx->runtime->ffx.Dispatch(&ctx->pcContext, &pcDesc.header);
            if (usingHostScope) {
                const HRESULT endHr = resourceScope->EndExternalPassResources();
                if (FAILED(endHr)) {
                    TracePrintf("[pc_compat][ffx_xbox] reactive EndExternalPassResources failed hr=0x%08X.\n",
                                static_cast<unsigned>(endHr));
                    if (rc == FFX_API_RETURN_OK) {
                        rc = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                        failStage = "reactive_scope_restore";
                    }
                }
            } else {
                if (rc == FFX_API_RETURN_OK) {
                    stateGuard.EmitTrailingUavIfNeeded(nativeCmdList.Get());
                }
                stateGuard.Exit();
            }
        }
    }
    if (ctx->passProbeEnabled) {
        const uint64_t seq = ctx->passProbeSeq.fetch_add(1u, std::memory_order_relaxed) + 1u;
        const uint64_t endTicks = QueryQpcNow();
        const double recUs = (endTicks >= probeStartTicks) ? QpcDeltaToUs(endTicks - probeStartTicks) : 0.0;
        char line[512]{};
        std::snprintf(
            line, sizeof(line),
            "seq=%llu kind=reactive rc=%u render=%ux%u force_common=%u "
            "src_states=0x%X/0x%X/0x%X eff_states=0x%X/0x%X/0x%X "
            "ptrs=%p/%p/%p rec_us=%.1f\n",
            static_cast<unsigned long long>(seq),
            static_cast<unsigned>(rc),
            src->renderSize.width,
            src->renderSize.height,
            forceCommon ? 1u : 0u,
            opaqueState, preState, outState,
            effOpaqueState, effPreState, effOutState,
            static_cast<const void*>(nativeOpaque.Get()),
            static_cast<const void*>(nativePre.Get()),
            static_cast<const void*>(nativeOut.Get()),
            recUs);
        AppendPassProbeLogLine(ctx->passProbeLogPath, line);
    }
    if (rc == FFX_API_RETURN_OK) {
        g_telemetry.dispatchReactiveOk.fetch_add(1u, std::memory_order_relaxed);
        if (notifier && nativeOut) {
            notifier->OnExternalUpscaleOutput(nativePre.Get(), nativeOut.Get(), outDesc.Format, 0u, 0u, nullptr);
        }
    } else {
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(rc, failStage);
    }
    FlushAfterDispatch(rc != FFX_API_RETURN_OK);
    return rc;
}

} // namespace

ffxReturnCode_t ShimFfxDispatch(
    ffxContext* context,
    const ffxDispatchDescHeader* desc) noexcept
{
    ShimUpscaleContext* ctx = UnwrapShimContext(context);
    if (!ctx || !desc) {
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "dispatch_param");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    if (desc->type == FFX_API_DISPATCH_DESC_TYPE_UPSCALE_GENERATEREACTIVEMASK) {
        return DispatchGenerateReactiveMask(
            ctx, reinterpret_cast<const ffxDispatchDescUpscaleGenerateReactiveMask*>(desc));
    }

    if (desc->type != FFX_API_DISPATCH_DESC_TYPE_UPSCALE) {
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE, "dispatch_unknown_desc");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }

    const auto* src = reinterpret_cast<const ffxDispatchDescUpscale*>(desc);

    ComPtr<ID3D12GraphicsCommandList> nativeCmdList;
    bool wrappedCmd = false;
    if (!pc_compat::UnwrapScarlettNativeCommandList(src->commandList, nativeCmdList, &wrappedCmd) || !nativeCmdList) {
        TracePrintf("[pc_compat][ffx_xbox] ffxDispatch failed to unwrap commandList=%p\n", src->commandList);
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "dispatch_unwrap_cmd");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    if (wrappedCmd) {
        g_telemetry.unwrappedCmdLists.fetch_add(1u, std::memory_order_relaxed);
    }

    ComPtr<pc_compat::IScarlettExternalPassNotifier> notifier;
    ComPtr<pc_compat::IScarlettExternalPassResourceScope> resourceScope;
    ComPtr<IScarlettExternalRecordingLifetime> recordingLifetime;
    if (wrappedCmd) {
        pc_compat::QueryScarlettExternalPassNotifier(src->commandList, notifier);
        pc_compat::QueryScarlettExternalPassResourceScope(src->commandList, resourceScope);
        pc_compat::QueryScarlettExternalRecordingLifetime(src->commandList, recordingLifetime);
    }
    pc_compat::ScopedExternalNativeComputePass passScope(notifier.Get());
    const bool forceCommon = (notifier && notifier->UsesCommonRestingResourceState() != FALSE);

    auto unwrapOpt = [](const FfxApiResource& r, ComPtr<ID3D12Resource>& out) noexcept {
        bool wrapped = false;
        if (r.resource && pc_compat::UnwrapScarlettNativeResource(r.resource, out, &wrapped) && out) {
            if (wrapped) {
                g_telemetry.unwrappedResources.fetch_add(1u, std::memory_order_relaxed);
            }
            return true;
        }
        out.Reset();
        return false;
    };

    ComPtr<ID3D12Resource> nativeColor;
    ComPtr<ID3D12Resource> nativeOutput;
    if (!unwrapOpt(src->color, nativeColor) || !unwrapOpt(src->output, nativeOutput)) {
        TracePrintf("[pc_compat][ffx_xbox] ffxDispatch missing required color (%p) or output (%p)\n",
                    src->color.resource, src->output.resource);
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "dispatch_unwrap_res");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    ComPtr<ID3D12Resource> nativeDepth;
    ComPtr<ID3D12Resource> nativeMv;
    ComPtr<ID3D12Resource> nativeExposure;
    ComPtr<ID3D12Resource> nativeReactive;
    ComPtr<ID3D12Resource> nativeTc;
    unwrapOpt(src->depth, nativeDepth);
    unwrapOpt(src->motionVectors, nativeMv);
    unwrapOpt(src->exposure, nativeExposure);
    unwrapOpt(src->reactive, nativeReactive);
    unwrapOpt(src->transparencyAndComposition, nativeTc);

    const D3D12_RESOURCE_DESC colorDesc = nativeColor->GetDesc();
    const D3D12_RESOURCE_DESC outputDesc = nativeOutput->GetDesc();
    const D3D12_RESOURCE_DESC depthDesc = nativeDepth ? nativeDepth->GetDesc() : D3D12_RESOURCE_DESC{};
    const D3D12_RESOURCE_DESC mvDesc = nativeMv ? nativeMv->GetDesc() : D3D12_RESOURCE_DESC{};

    const uint32_t maxColorW = std::min(static_cast<uint32_t>(colorDesc.Width), ctx->maxRenderWidth);
    const uint32_t maxColorH = std::min(colorDesc.Height, ctx->maxRenderHeight);
    const uint32_t maxOutW = std::min(static_cast<uint32_t>(outputDesc.Width), ctx->maxUpscaleWidth);
    const uint32_t maxOutH = std::min(outputDesc.Height, ctx->maxUpscaleHeight);

    uint32_t renderW = src->renderSize.width > 0u
        ? std::min(src->renderSize.width, maxColorW)
        : maxColorW;
    uint32_t renderH = src->renderSize.height > 0u
        ? std::min(src->renderSize.height, maxColorH)
        : maxColorH;
    uint32_t liveOverrideW = 0u;
    uint32_t liveOverrideH = 0u;
    if (TryGetLiveOverrideRenderDimensions(liveOverrideW, liveOverrideH)) {
        renderW = std::min(liveOverrideW, maxColorW);
        renderH = std::min(liveOverrideH, maxColorH);
    }
    const uint32_t upscaleW = src->upscaleSize.width > 0u
        ? std::min(src->upscaleSize.width, maxOutW)
        : maxOutW;
    const uint32_t upscaleH = src->upscaleSize.height > 0u
        ? std::min(src->upscaleSize.height, maxOutH)
        : maxOutH;

    if (renderW == 0u || renderH == 0u || upscaleW == 0u || upscaleH == 0u) {
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "dispatch_zero_size");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    g_telemetry.lastRenderW.store(renderW, std::memory_order_relaxed);
    g_telemetry.lastRenderH.store(renderH, std::memory_order_relaxed);
    g_telemetry.lastDisplayW.store(upscaleW, std::memory_order_relaxed);
    g_telemetry.lastDisplayH.store(upscaleH, std::memory_order_relaxed);
    g_telemetry.hasDepth.store(nativeDepth ? 1u : 0u, std::memory_order_relaxed);
    g_telemetry.hasMv.store(nativeMv ? 1u : 0u, std::memory_order_relaxed);
    g_telemetry.lastDepthFmt.store(
        nativeDepth ? static_cast<uint32_t>(depthDesc.Format) : 0u,
        std::memory_order_relaxed);
    g_telemetry.lastColorFmt.store(static_cast<uint32_t>(colorDesc.Format), std::memory_order_relaxed);
    g_telemetry.lastOutputFmt.store(static_cast<uint32_t>(outputDesc.Format), std::memory_order_relaxed);
    g_telemetry.lastMvFmt.store(
        nativeMv ? static_cast<uint32_t>(mvDesc.Format) : 0u,
        std::memory_order_relaxed);
    g_telemetry.lastColorResW.store(static_cast<uint32_t>(colorDesc.Width), std::memory_order_relaxed);
    g_telemetry.lastColorResH.store(colorDesc.Height, std::memory_order_relaxed);
    g_telemetry.lastOutResW.store(static_cast<uint32_t>(outputDesc.Width), std::memory_order_relaxed);
    g_telemetry.lastOutResH.store(outputDesc.Height, std::memory_order_relaxed);
    g_telemetry.lastDepthResW.store(nativeDepth ? static_cast<uint32_t>(depthDesc.Width) : 0u, std::memory_order_relaxed);
    g_telemetry.lastDepthResH.store(nativeDepth ? depthDesc.Height : 0u, std::memory_order_relaxed);
    g_telemetry.lastMvResW.store(nativeMv ? static_cast<uint32_t>(mvDesc.Width) : 0u, std::memory_order_relaxed);
    g_telemetry.lastMvResH.store(nativeMv ? mvDesc.Height : 0u, std::memory_order_relaxed);
    g_telemetry.lastForceCommon.store(forceCommon ? 1u : 0u, std::memory_order_relaxed);
    g_telemetry.lastSrcColorState.store(src->color.state, std::memory_order_relaxed);
    g_telemetry.lastSrcDepthState.store(src->depth.state, std::memory_order_relaxed);
    g_telemetry.lastSrcMvState.store(src->motionVectors.state, std::memory_order_relaxed);
    g_telemetry.lastSrcOutState.store(src->output.state, std::memory_order_relaxed);
    g_telemetry.hasExposure.store(nativeExposure ? 1u : 0u, std::memory_order_relaxed);
    g_telemetry.hasReactive.store(nativeReactive ? 1u : 0u, std::memory_order_relaxed);
    g_telemetry.hasTc.store(nativeTc ? 1u : 0u, std::memory_order_relaxed);
    g_telemetry.lastDispatchFlags.store(
        src->flags & kFfxApiUpscaleDispatchFlagsPcMask,
        std::memory_order_relaxed);

    auto resolveFfxState = [forceCommon](uint32_t callerState, uint32_t defaultState) noexcept -> uint32_t {
        if (forceCommon) {
            return FFX_API_RESOURCE_STATE_COMMON;
        }
        return callerState != 0u ? callerState : defaultState;
    };

    const uint32_t colorFfxState = resolveFfxState(src->color.state, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t depthFfxState = resolveFfxState(src->depth.state, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t mvFfxState = resolveFfxState(src->motionVectors.state, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t exposureFfxState = resolveFfxState(src->exposure.state, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t reactiveFfxState = resolveFfxState(src->reactive.state, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t tcFfxState = resolveFfxState(src->transparencyAndComposition.state, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t outputFfxState = resolveFfxState(src->output.state, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);

    const bool outputSupportsUav =
        ((outputDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) &&
        !IsSrgbFormat(outputDesc.Format) &&
        (outputDesc.SampleDesc.Count <= 1u) &&
        (nativeOutput.Get() != nativeColor.Get());

    bool dispatchSucceeded = false;
    bool usedPcSdk = false;
    bool usingScratchOutput = false;
    bool bypassUsed = false;
    ffxReturnCode_t dispatchErr = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    const char* dispatchFailStage = "dispatch_fallback";
    const uint64_t probeStartTicks = ctx->passProbeEnabled ? QueryQpcNow() : 0ull;
    uint32_t probeEffColorState = colorFfxState;
    uint32_t probeEffDepthState = depthFfxState;
    uint32_t probeEffMvState = mvFfxState;
    uint32_t probeEffOutState = outputFfxState;
    bool probeResetUsed = src->reset;
    float probePreExp = src->preExposure;
    float probeDtMs = src->frameTimeDelta;
    float probeNear = src->cameraNear;
    float probeFar = src->cameraFar;
    float probeJitterX = src->jitterOffset.x;
    float probeJitterY = src->jitterOffset.y;
    float probeMvScaleX = src->motionVectorScale.x;
    float probeMvScaleY = src->motionVectorScale.y;
    {
        std::lock_guard<std::mutex> ctxLock(ctx->mutex);
        const bool unpackColor = NeedsPackedHdrUnpack(colorDesc.Format, src->color.description.format);
        ID3D12Resource* dispatchColor = nativeColor.Get();
        const D3D12_RESOURCE_DESC* colorDispatchDesc = &colorDesc;
        if (unpackColor) {
            auto& converted = ctx->packedColorInputs[0];
            if ((wrappedCmd && !recordingLifetime) ||
                FAILED(ctx->UnpackInputLocked(nativeCmdList.Get(), recordingLifetime.Get(),
                    resourceScope.Get(), nativeColor.Get(), colorDesc, FfxStateToD3D12State(colorFfxState),
                    true, converted))) {
                g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
                RecordTelemetryError(FFX_API_RETURN_ERROR_RUNTIME_ERROR, "dispatch_packed_hdr_unpack");
                FlushAfterDispatch(true);
                return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
            }
            dispatchColor = converted.texture.Get();
            colorDispatchDesc = &converted.desc;
        }
        const D3D12_RESOURCE_STATES dispatchColorState = unpackColor
            ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : FfxStateToD3D12State(colorFfxState);

        ID3D12Resource* uavTarget = nativeOutput.Get();
        const D3D12_RESOURCE_DESC* uavTargetDesc = &outputDesc;
        uint32_t uavTargetFfxState = outputFfxState;
        if (!outputSupportsUav) {
            const DXGI_FORMAT scratchFmt = ResolveUavCompatibleFormat(outputDesc.Format);
            if (!ctx->EnsureUpscalerTextureLocked(ctx->uavScratch, ctx->uavScratchDesc,
                    static_cast<uint32_t>(outputDesc.Width), outputDesc.Height, scratchFmt,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) {
                g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
                RecordTelemetryError(FFX_API_RETURN_ERROR_RUNTIME_ERROR, "dispatch_scratch");
                FlushAfterDispatch(true);
                return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
            }
            uavTarget = ctx->uavScratch.Get();
            uavTargetDesc = &ctx->uavScratchDesc;
            uavTargetFfxState = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
            usingScratchOutput = true;
        }

        auto finishScratchCopyIfNeeded = [&](HRESULT& outErrorHr, const char*& outFailStage) noexcept -> bool {
            outErrorHr = S_OK;
            outFailStage = nullptr;
            if (!usingScratchOutput) {
                return true;
            }
            const D3D12_RESOURCE_STATES outRestState = FfxStateToD3D12State(outputFfxState);
            if (resourceScope) {
                pc_compat::ExternalPassResourceBinding dstBind{
                    nativeOutput.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_COPY_DEST, outRestState, TRUE,
                };
                const HRESULT beginHr = resourceScope->BeginExternalPassResources(1u, &dstBind);
                if (FAILED(beginHr)) {
                    outErrorHr = beginHr;
                    outFailStage = "scratch_copy_scope_begin";
                    TracePrintf("[pc_compat][ffx_xbox] scratch copy BeginExternalPassResources failed hr=0x%08X.\n",
                                static_cast<unsigned>(beginHr));
                    return false;
                }
                D3D12_RESOURCE_BARRIER scratchBarrier{};
                scratchBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                scratchBarrier.Transition = {
                    uavTarget, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE,
                };
                nativeCmdList->ResourceBarrier(1u, &scratchBarrier);
                nativeCmdList->CopyResource(nativeOutput.Get(), uavTarget);
                std::swap(scratchBarrier.Transition.StateBefore, scratchBarrier.Transition.StateAfter);
                nativeCmdList->ResourceBarrier(1u, &scratchBarrier);
                const HRESULT endHr = resourceScope->EndExternalPassResources();
                if (FAILED(endHr)) {
                    outErrorHr = endHr;
                    outFailStage = "scratch_copy_scope_restore";
                    TracePrintf("[pc_compat][ffx_xbox] scratch copy EndExternalPassResources failed hr=0x%08X.\n",
                                static_cast<unsigned>(endHr));
                    return false;
                }
                g_telemetry.scratchOutputCopies.fetch_add(1u, std::memory_order_relaxed);
                return true;
            }
            std::array<D3D12_RESOURCE_BARRIER, 2> preCopy{};
            UINT preCount = 0u;
            preCopy[preCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            preCopy[preCount].Transition = {
                uavTarget, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE,
            };
            ++preCount;
            if (outRestState != D3D12_RESOURCE_STATE_COPY_DEST) {
                preCopy[preCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                preCopy[preCount].Transition = {
                    nativeOutput.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    outRestState, D3D12_RESOURCE_STATE_COPY_DEST,
                };
                ++preCount;
            }
            nativeCmdList->ResourceBarrier(preCount, preCopy.data());
            nativeCmdList->CopyResource(nativeOutput.Get(), uavTarget);
            for (UINT i = 0u; i < preCount; ++i) {
                std::swap(preCopy[i].Transition.StateBefore, preCopy[i].Transition.StateAfter);
            }
            nativeCmdList->ResourceBarrier(preCount, preCopy.data());
            g_telemetry.scratchOutputCopies.fetch_add(1u, std::memory_order_relaxed);
            return true;
        };

        const FsrRuntimeConfigSnapshot rtCfg = GetFsrRuntimeConfigSnapshot();
        const bool bypassRequested =
            (rtCfg.mode == FsrControlMode::Off || rtCfg.mode == FsrControlMode::Bypass);
        bypassUsed = bypassRequested;
        const bool runtimeForceFallback = rtCfg.forceFallback;
        const bool historyResetOverride = ConsumePendingHistoryReset();

        const float rawSharpness = (rtCfg.sharpnessOverride >= 0.0f)
            ? rtCfg.sharpnessOverride
            : src->sharpness;
        const float clampedSharpness = std::isfinite(rawSharpness)
            ? std::clamp(rawSharpness, 0.0f, 1.0f)
            : 0.0f;
        const bool enableSharpening =
            ((rtCfg.sharpnessOverride >= 0.0f) ? (clampedSharpness > 0.001f)
                                               : (src->enableSharpening && (clampedSharpness > 0.001f))) &&
            !bypassRequested;

        const bool fallbackAllowedForDispatch =
            runtimeForceFallback || ctx->fallbackMode || ctx->fallbackAllowed;
        bool scopeStateFailed = false;

        if (!bypassRequested && !runtimeForceFallback && !ctx->fallbackMode) {
            if (ctx->pcContext != nullptr &&
                ctx->runtime && ctx->runtime->IsReady() &&
                nativeDepth != nullptr && nativeMv != nullptr &&
                colorDesc.SampleDesc.Count <= 1u && depthDesc.SampleDesc.Count <= 1u) {

                std::array<pc_compat::ExternalPassResourceBinding, 8u> hostBindings{};
                UINT hostBindCount = 0u;
                auto addHostBinding = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES req, uint32_t ffxRest, bool isWrite) noexcept {
                    if (r && hostBindCount < hostBindings.size()) {
                        hostBindings[hostBindCount++] = {
                            r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            req, FfxStateToD3D12State(ffxRest), isWrite ? TRUE : FALSE,
                        };
                    }
                };
                const DXGI_FORMAT depthFormat = SanitizeScarlettDxgiFormat(depthDesc.Format);
                const bool unpackDepth = depthFormat == DXGI_FORMAT_R24G8_TYPELESS ||
                    depthFormat == DXGI_FORMAT_D24_UNORM_S8_UINT || depthFormat == DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                if (!unpackColor) {
                    addHostBinding(dispatchColor, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, colorFfxState, false);
                }
                if (!unpackDepth) {
                    addHostBinding(nativeDepth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, depthFfxState, false);
                }
                addHostBinding(nativeMv.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mvFfxState, false);
                addHostBinding(nativeExposure.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, exposureFfxState, false);
                addHostBinding(nativeReactive.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, reactiveFfxState, false);
                addHostBinding(nativeTc.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, tcFfxState, false);
                if (!usingScratchOutput) {
                    addHostBinding(uavTarget, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, uavTargetFfxState, true);
                }
                bool usingHostScope = false;
                const HRESULT retainHr = ctx->RetainForPcDispatch(
                    wrappedCmd, recordingLifetime.Get(), usingScratchOutput ? uavTarget : nullptr);
                if (FAILED(retainHr)) {
                    g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
                    RecordTelemetryError(FFX_API_RETURN_ERROR_RUNTIME_ERROR, "dispatch_pc_sdk_context_lease");
                    FlushAfterDispatch(true);
                    return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                }
                if (unpackDepth && FAILED(ctx->UnpackInputLocked(nativeCmdList.Get(), recordingLifetime.Get(),
                        resourceScope.Get(), nativeDepth.Get(), depthDesc, FfxStateToD3D12State(depthFfxState),
                        false, ctx->depthInput))) {
                    g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
                    RecordTelemetryError(FFX_API_RETURN_ERROR_RUNTIME_ERROR, "dispatch_pc_sdk_depth_unpack");
                    FlushAfterDispatch(true);
                    return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                }
                if (resourceScope) {
                    const HRESULT beginHr = resourceScope->BeginExternalPassResources(hostBindCount, hostBindings.data());
                    if (SUCCEEDED(beginHr)) {
                        usingHostScope = true;
                    } else {
                        scopeStateFailed = true;
                        dispatchErr = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                        dispatchFailStage = "dispatch_pc_sdk_scope_begin";
                        TracePrintf("[pc_compat][ffx_xbox] PC ffxDispatch BeginExternalPassResources failed hr=0x%08X.\n",
                                    static_cast<unsigned>(beginHr));
                    }
                }

                if (!scopeStateFailed) {
                ScopedFfxResourceStates stateGuard;
                const uint32_t effColorState = usingHostScope || unpackColor
                    ? FFX_API_RESOURCE_STATE_COMPUTE_READ
                    : stateGuard.PrepareInput(dispatchColor, colorFfxState);
                const uint32_t effDepthState = usingHostScope || unpackDepth
                    ? FFX_API_RESOURCE_STATE_COMPUTE_READ
                    : stateGuard.PrepareInput(nativeDepth.Get(), depthFfxState);
                const uint32_t effMvState = usingHostScope
                    ? FFX_API_RESOURCE_STATE_COMPUTE_READ
                    : stateGuard.PrepareInput(nativeMv.Get(), mvFfxState);
                const uint32_t effExposureState = nativeExposure
                    ? (usingHostScope ? FFX_API_RESOURCE_STATE_COMPUTE_READ
                                      : stateGuard.PrepareInput(nativeExposure.Get(), exposureFfxState))
                    : exposureFfxState;
                const uint32_t effReactiveState = nativeReactive
                    ? (usingHostScope ? FFX_API_RESOURCE_STATE_COMPUTE_READ
                                      : stateGuard.PrepareInput(nativeReactive.Get(), reactiveFfxState))
                    : reactiveFfxState;
                const uint32_t effTcState = nativeTc
                    ? (usingHostScope ? FFX_API_RESOURCE_STATE_COMPUTE_READ
                                      : stateGuard.PrepareInput(nativeTc.Get(), tcFfxState))
                    : tcFfxState;
                const uint32_t effOutState = usingHostScope
                    ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS
                    : stateGuard.PrepareUavOutput(uavTarget, uavTargetFfxState, !usingScratchOutput);
                probeEffColorState = effColorState;
                probeEffDepthState = effDepthState;
                probeEffMvState = effMvState;
                probeEffOutState = effOutState;

                ffxDispatchDescUpscale pcDispatch{};
                pcDispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
                pcDispatch.header.pNext = nullptr;
                pcDispatch.commandList = nativeCmdList.Get();

                pcDispatch.color = BuildRefreshedFfxResourceFromDesc(
                    dispatchColor, *colorDispatchDesc, effColorState, false, false, src->color.description.format);
                pcDispatch.depth = BuildRefreshedFfxResourceFromDesc(
                    unpackDepth ? ctx->depthInput.texture.Get() : nativeDepth.Get(),
                    unpackDepth ? ctx->depthInput.desc : depthDesc, effDepthState,
                    true, false, src->depth.description.format);
                pcDispatch.motionVectors = BuildRefreshedFfxResourceFromDesc(
                    nativeMv.Get(), mvDesc, effMvState, false, false, src->motionVectors.description.format);
                if (nativeExposure) {
                    pcDispatch.exposure = BuildRefreshedFfxResource(
                        nativeExposure.Get(), effExposureState, false, false, src->exposure.description.format);
                }
                if (nativeReactive) {
                    pcDispatch.reactive = BuildRefreshedFfxResource(
                        nativeReactive.Get(), effReactiveState, false, false, src->reactive.description.format);
                }
                if (nativeTc) {
                    pcDispatch.transparencyAndComposition = BuildRefreshedFfxResource(
                        nativeTc.Get(), effTcState, false, false, src->transparencyAndComposition.description.format);
                }
                pcDispatch.output = BuildRefreshedFfxResourceFromDesc(
                    uavTarget, *uavTargetDesc, effOutState, false, true, src->output.description.format);

                pcDispatch.jitterOffset.x = std::isfinite(src->jitterOffset.x) ? src->jitterOffset.x : 0.0f;
                pcDispatch.jitterOffset.y = std::isfinite(src->jitterOffset.y) ? src->jitterOffset.y : 0.0f;
                pcDispatch.motionVectorScale.x = std::isfinite(src->motionVectorScale.x) ? src->motionVectorScale.x : 1.0f;
                pcDispatch.motionVectorScale.y = std::isfinite(src->motionVectorScale.y) ? src->motionVectorScale.y : 1.0f;
                const uint32_t pcRenderW = (ctx->pcMaxRenderWidth > 0u)
                    ? std::min(renderW, std::min(ctx->pcMaxRenderWidth, upscaleW))
                    : std::min(renderW, upscaleW);
                const uint32_t pcRenderH = (ctx->pcMaxRenderHeight > 0u)
                    ? std::min(renderH, std::min(ctx->pcMaxRenderHeight, upscaleH))
                    : std::min(renderH, upscaleH);
                pcDispatch.renderSize = {std::max(1u, pcRenderW), std::max(1u, pcRenderH)};
                pcDispatch.upscaleSize = {upscaleW, upscaleH};
                pcDispatch.enableSharpening = enableSharpening;
                pcDispatch.sharpness = clampedSharpness;
                // Clamp frameTimeDelta to [0.1, 66.7] ms (>= 15 FPS real-time ceiling).
                // AMD FSR 3.1.4 takes milliseconds and decays temporal lock lifetimes and
                // auto-exposure smoothing by frameTimeDelta * 0.001 s; passing ~1000 ms on
                // slow frames expires temporal locks every frame and snaps auto-exposure,
                // while <= 66.7 ms is a no-op at >= 15 FPS.
                constexpr float kMaxRealTimeFrameTimeDeltaMs = 66.7f;
                pcDispatch.frameTimeDelta = (std::isfinite(src->frameTimeDelta) && src->frameTimeDelta > 0.0f)
                    ? std::clamp(src->frameTimeDelta, 0.1f, kMaxRealTimeFrameTimeDeltaMs)
                    : 16.6667f;
                pcDispatch.preExposure = (std::isfinite(src->preExposure) && src->preExposure > 1e-4f)
                    ? src->preExposure
                    : 1.0f;
                const bool autoFirstOrResizeReset =
                    !ctx->hasDispatchedPcSdk ||
                    ctx->lastDispatchedRenderW != pcDispatch.renderSize.width ||
                    ctx->lastDispatchedRenderH != pcDispatch.renderSize.height ||
                    ctx->lastDispatchedUpscaleW != pcDispatch.upscaleSize.width ||
                    ctx->lastDispatchedUpscaleH != pcDispatch.upscaleSize.height;
                pcDispatch.reset = src->reset || historyResetOverride || autoFirstOrResizeReset;
                auto sanitizePlane = [](float val, float fallback) noexcept -> float {
                    if (std::isfinite(val) && val > 0.0f) {
                        return val;
                    }
                    if (std::isinf(val) && val > 0.0f) {
                        return FLT_MAX;
                    }
                    return fallback;
                };
                const bool depthInverted = (ctx->createFlags & FFX_UPSCALE_ENABLE_DEPTH_INVERTED) != 0u;
                const bool depthInfinite = (ctx->createFlags & FFX_UPSCALE_ENABLE_DEPTH_INFINITE) != 0u;
                const float defaultNear = depthInverted ? (depthInfinite ? FLT_MAX : 10000.0f) : 0.1f;
                const float defaultFar = depthInverted ? 0.1f : (depthInfinite ? FLT_MAX : 10000.0f);
                pcDispatch.cameraNear = sanitizePlane(src->cameraNear, defaultNear);
                pcDispatch.cameraFar = sanitizePlane(src->cameraFar, defaultFar);
                if (!depthInfinite && std::fabs(pcDispatch.cameraNear - pcDispatch.cameraFar) < 1e-5f) {
                    pcDispatch.cameraNear = defaultNear;
                    pcDispatch.cameraFar = defaultFar;
                }
                pcDispatch.cameraFovAngleVertical =
                    (std::isfinite(src->cameraFovAngleVertical) && src->cameraFovAngleVertical > 0.01f)
                        ? std::clamp(src->cameraFovAngleVertical, 0.05f, 3.05f)
                        : 1.0471976f;
                pcDispatch.viewSpaceToMetersFactor =
                    (std::isfinite(src->viewSpaceToMetersFactor) && src->viewSpaceToMetersFactor > 0.0f)
                        ? src->viewSpaceToMetersFactor
                        : 1.0f;
                pcDispatch.flags = src->flags & kFfxApiUpscaleDispatchFlagsPcMask;

                g_telemetry.lastResetFlag.store(pcDispatch.reset ? 1u : 0u, std::memory_order_relaxed);
                if (pcDispatch.reset) {
                    g_telemetry.resetCount.fetch_add(1u, std::memory_order_relaxed);
                }
                g_telemetry.lastPreExposureBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.preExposure), std::memory_order_relaxed);
                g_telemetry.lastCameraNearBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.cameraNear), std::memory_order_relaxed);
                g_telemetry.lastCameraFarBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.cameraFar), std::memory_order_relaxed);
                g_telemetry.lastMvScaleXBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.motionVectorScale.x), std::memory_order_relaxed);
                g_telemetry.lastMvScaleYBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.motionVectorScale.y), std::memory_order_relaxed);
                g_telemetry.lastJitterXBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.jitterOffset.x), std::memory_order_relaxed);
                g_telemetry.lastJitterYBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.jitterOffset.y), std::memory_order_relaxed);
                g_telemetry.lastFrameTimeDeltaBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.frameTimeDelta), std::memory_order_relaxed);
                g_telemetry.lastCameraFovBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.cameraFovAngleVertical), std::memory_order_relaxed);
                g_telemetry.lastEnableSharpening.store(
                    pcDispatch.enableSharpening ? 1u : 0u, std::memory_order_relaxed);
                g_telemetry.lastSharpnessBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.sharpness), std::memory_order_relaxed);

                probeResetUsed = pcDispatch.reset;
                probePreExp = pcDispatch.preExposure;
                probeDtMs = pcDispatch.frameTimeDelta;
                probeNear = pcDispatch.cameraNear;
                probeFar = pcDispatch.cameraFar;
                probeJitterX = pcDispatch.jitterOffset.x;
                probeJitterY = pcDispatch.jitterOffset.y;
                probeMvScaleX = pcDispatch.motionVectorScale.x;
                probeMvScaleY = pcDispatch.motionVectorScale.y;

                if (!usingHostScope) {
                    stateGuard.Enter(nativeCmdList.Get());
                }
                const ffxReturnCode_t rc = ctx->runtime->ffx.Dispatch(&ctx->pcContext, &pcDispatch.header);
                if (rc == FFX_API_RETURN_OK) {
                    // When using scratch output, finishScratchCopyIfNeeded immediately emits a
                    // UAV -> COPY_SOURCE transition barrier which already synchronizes UAV writes.
                    // When direct UAV output is active, EndExternalPassResources / stateGuard.Exit
                    // restores exact host state and guarantees trailing UAV visibility.
                    HRESULT restoreHr = S_OK;
                    const char* restoreStage = nullptr;
                    if (usingHostScope) {
                        restoreHr = resourceScope->EndExternalPassResources();
                        if (FAILED(restoreHr)) {
                            restoreStage = "dispatch_pc_sdk_scope_restore";
                        }
                    } else {
                        stateGuard.EmitTrailingUavIfNeeded(nativeCmdList.Get());
                        stateGuard.Exit();
                    }
                    if (SUCCEEDED(restoreHr)) {
                        static_cast<void>(finishScratchCopyIfNeeded(restoreHr, restoreStage));
                    }
                    if (SUCCEEDED(restoreHr)) {
                        ctx->hasDispatchedPcSdk = true;
                        ctx->lastDispatchedRenderW = pcDispatch.renderSize.width;
                        ctx->lastDispatchedRenderH = pcDispatch.renderSize.height;
                        ctx->lastDispatchedUpscaleW = pcDispatch.upscaleSize.width;
                        ctx->lastDispatchedUpscaleH = pcDispatch.upscaleSize.height;
                        dispatchSucceeded = true;
                        usedPcSdk = true;
                    } else {
                        scopeStateFailed = true;
                        dispatchErr = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                        dispatchFailStage = restoreStage ? restoreStage : "dispatch_pc_sdk_scope_restore";
                        TracePrintf("[pc_compat][ffx_xbox] PC ffxDispatch state restore failed (%s hr=0x%08X).\n",
                                    dispatchFailStage, static_cast<unsigned>(restoreHr));
                    }
                } else {
                    if (usingHostScope) {
                        const HRESULT endHr = resourceScope->EndExternalPassResources();
                        if (FAILED(endHr)) {
                            scopeStateFailed = true;
                            TracePrintf("[pc_compat][ffx_xbox] PC ffxDispatch error-path EndExternalPassResources failed hr=0x%08X.\n",
                                        static_cast<unsigned>(endHr));
                        }
                    } else {
                        stateGuard.Exit();
                    }
                    dispatchErr = rc;
                    dispatchFailStage = "dispatch_pc_sdk";
                    RecordTelemetryError(rc, "dispatch_pc_sdk");
                    TracePrintf("[pc_compat][ffx_xbox] PC ffxDispatch failed rc=%u%s.\n",
                                static_cast<unsigned>(rc),
                                (fallbackAllowedForDispatch && !scopeStateFailed)
                                    ? "; falling back (test/WARP mode)"
                                    : "; fallback disabled");
                }
                } // if (!scopeStateFailed)
            } else if (!fallbackAllowedForDispatch) {
                if (ctx->pcContext == nullptr || !ctx->runtime || !ctx->runtime->IsReady()) {
                    dispatchErr = FFX_API_RETURN_NO_PROVIDER;
                    dispatchFailStage = "dispatch_no_pc_sdk";
                } else {
                    dispatchErr = FFX_API_RETURN_ERROR_PARAMETER;
                    dispatchFailStage = "dispatch_missing_inputs";
                }
                TracePrintf(
                    "[pc_compat][ffx_xbox] PC ffxDispatch rejected on HW GPU (%s; depth=%d mv=%d msaa=%u/%u); fallback disabled in production.\n",
                    dispatchFailStage,
                    nativeDepth ? 1 : 0,
                    nativeMv ? 1 : 0,
                    static_cast<unsigned>(colorDesc.SampleDesc.Count),
                    static_cast<unsigned>(depthDesc.SampleDesc.Count));
            }
        }

        if (!dispatchSucceeded && !scopeStateFailed && (bypassRequested || fallbackAllowedForDispatch)) {
            // Explicit bypass mode (UpscalerMode=Off/Bypass) or gated fallback (forceFallback / WARP / unsupported GPU)
            const D3D12_RESOURCE_STATES colorRest = dispatchColorState;
            const D3D12_RESOURCE_STATES uavRest = FfxStateToD3D12State(uavTargetFfxState);
            std::array<pc_compat::ExternalPassResourceBinding, 2u> fbBindings{};
            UINT fbBindCount = 0u;
            if (!unpackColor) {
                fbBindings[fbBindCount++] = {
                    dispatchColor, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, colorRest, FALSE,
                };
            }
            if (!usingScratchOutput) {
                fbBindings[fbBindCount++] = {
                    uavTarget, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, uavRest, TRUE,
                };
            }
            bool fbHostScoped = false;
            if (resourceScope) {
                const HRESULT fbBeginHr = resourceScope->BeginExternalPassResources(fbBindCount, fbBindings.data());
                if (SUCCEEDED(fbBeginHr)) {
                    fbHostScoped = true;
                } else {
                    scopeStateFailed = true;
                    dispatchErr = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                    dispatchFailStage = "dispatch_fallback_scope_begin";
                    TracePrintf("[pc_compat][ffx_xbox] fallback BeginExternalPassResources failed hr=0x%08X.\n",
                                static_cast<unsigned>(fbBeginHr));
                }
            }
            HRESULT fbHr = E_FAIL;
            if (!scopeStateFailed) {
                const D3D12_RESOURCE_STATES fbColorState = fbHostScoped
                    ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                    : colorRest;
                const D3D12_RESOURCE_STATES fbUavState = fbHostScoped
                    ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                    : uavRest;
                const bool emitTrailingUavBarrier =
                    !fbHostScoped && !usingScratchOutput && (uavRest == D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                fbHr = ctx->RecordFallbackUpscaleLocked(
                    nativeCmdList.Get(),
                    recordingLifetime.Get(),
                    dispatchColor,
                    *colorDispatchDesc,
                    ResolveSrvCompatibleFormat(colorDispatchDesc->Format),
                    fbColorState,
                    uavTarget,
                    *uavTargetDesc,
                    fbUavState,
                    nativeOutput.Get(),
                    renderW,
                    renderH,
                    upscaleW,
                    upscaleH,
                    enableSharpening,
                    clampedSharpness,
                    emitTrailingUavBarrier);
                if (fbHostScoped) {
                    const HRESULT fbEndHr = resourceScope->EndExternalPassResources();
                    if (FAILED(fbEndHr)) {
                        scopeStateFailed = true;
                        dispatchErr = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                        dispatchFailStage = "dispatch_fallback_scope_restore";
                        TracePrintf("[pc_compat][ffx_xbox] fallback EndExternalPassResources failed hr=0x%08X.\n",
                                    static_cast<unsigned>(fbEndHr));
                    }
                }
            }
            if (!scopeStateFailed && SUCCEEDED(fbHr)) {
                HRESULT scratchHr = S_OK;
                const char* scratchStage = nullptr;
                if (finishScratchCopyIfNeeded(scratchHr, scratchStage)) {
                    dispatchSucceeded = true;
                } else {
                    scopeStateFailed = true;
                    dispatchErr = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                    dispatchFailStage = scratchStage ? scratchStage : "scratch_copy_scope_restore";
                }
            } else if (!scopeStateFailed && fbHr != E_NOTIMPL) {
                dispatchErr = fbHr == E_OUTOFMEMORY
                    ? FFX_API_RETURN_ERROR_MEMORY
                    : FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                dispatchFailStage = "dispatch_fallback_binding";
                TracePrintf("[pc_compat][ffx_xbox] fallback descriptor binding failed hr=0x%08X.\n",
                            static_cast<unsigned>(fbHr));
            } else if (!scopeStateFailed && !unpackColor && colorDesc.Format == outputDesc.Format) {
                // Last-resort safe copy fallback if shader compiler is unavailable
                const D3D12_RESOURCE_STATES outRest = FfxStateToD3D12State(outputFfxState);
                std::array<pc_compat::ExternalPassResourceBinding, 2u> copyBindings{
                    pc_compat::ExternalPassResourceBinding{
                        nativeColor.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COPY_SOURCE, colorRest, FALSE,
                    },
                    pc_compat::ExternalPassResourceBinding{
                        nativeOutput.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COPY_DEST, outRest, TRUE,
                    },
                };
                bool copyHostScoped = false;
                if (resourceScope && (nativeColor.Get() != nativeOutput.Get())) {
                    const HRESULT copyBeginHr = resourceScope->BeginExternalPassResources(2u, copyBindings.data());
                    if (SUCCEEDED(copyBeginHr)) {
                        copyHostScoped = true;
                    } else {
                        scopeStateFailed = true;
                        dispatchErr = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                        dispatchFailStage = "dispatch_copy_scope_begin";
                        TracePrintf("[pc_compat][ffx_xbox] copy fallback BeginExternalPassResources failed hr=0x%08X.\n",
                                    static_cast<unsigned>(copyBeginHr));
                    }
                }
                if (!scopeStateFailed) {
                    std::array<D3D12_RESOURCE_BARRIER, 2> barriers{};
                    UINT bCount = 0u;
                    if (!copyHostScoped) {
                        if (colorRest != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                            barriers[bCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            barriers[bCount].Transition = {
                                nativeColor.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                colorRest, D3D12_RESOURCE_STATE_COPY_SOURCE,
                            };
                            ++bCount;
                        }
                        if (outRest != D3D12_RESOURCE_STATE_COPY_DEST) {
                            barriers[bCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            barriers[bCount].Transition = {
                                nativeOutput.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                outRest, D3D12_RESOURCE_STATE_COPY_DEST,
                            };
                            ++bCount;
                        }
                        if (bCount > 0u) {
                            nativeCmdList->ResourceBarrier(bCount, barriers.data());
                        }
                    }
                    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
                    dstLoc.pResource = nativeOutput.Get();
                    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
                    srcLoc.pResource = nativeColor.Get();
                    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    D3D12_BOX box{0u, 0u, 0u, std::min(renderW, upscaleW), std::min(renderH, upscaleH), 1u};
                    nativeCmdList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, &box);
                    if (copyHostScoped) {
                        const HRESULT copyEndHr = resourceScope->EndExternalPassResources();
                        if (FAILED(copyEndHr)) {
                            scopeStateFailed = true;
                            dispatchErr = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                            dispatchFailStage = "dispatch_copy_scope_restore";
                            TracePrintf("[pc_compat][ffx_xbox] copy fallback EndExternalPassResources failed hr=0x%08X.\n",
                                        static_cast<unsigned>(copyEndHr));
                        }
                    } else if (bCount > 0u) {
                        for (UINT i = 0u; i < bCount; ++i) {
                            std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
                        }
                        nativeCmdList->ResourceBarrier(bCount, barriers.data());
                    }
                    if (!scopeStateFailed) {
                        usingScratchOutput = false;
                        dispatchSucceeded = true;
                    }
                }
            }
        }
    }

    if (ctx->passProbeEnabled) {
        const uint64_t seq = ctx->passProbeSeq.fetch_add(1u, std::memory_order_relaxed) + 1u;
        const uint64_t endTicks = QueryQpcNow();
        const double recUs = (endTicks >= probeStartTicks) ? QpcDeltaToUs(endTicks - probeStartTicks) : 0.0;
        const char* modeLabel = dispatchSucceeded
            ? (usedPcSdk ? "pc_sdk" : (bypassUsed ? "bypass" : "fallback"))
            : "fail";
        const D3D12_RESOURCE_DESC expDesc = nativeExposure ? nativeExposure->GetDesc() : D3D12_RESOURCE_DESC{};
        const D3D12_RESOURCE_DESC reactDesc = nativeReactive ? nativeReactive->GetDesc() : D3D12_RESOURCE_DESC{};
        char line[1024]{};
        std::snprintf(
            line, sizeof(line),
            "seq=%llu kind=upscale mode=%s rc=%u render=%ux%u display=%ux%u "
            "cflags=0x%X dflags=0x%X reset=%u pre_exp=%.4f dt_ms=%.2f near=%.3f far=%.3f "
            "jitter=%.4f,%.4f mv_scale=%.2fx%.2f force_common=%u scratch=%u "
            "fmts=%u/%u/%u/%u/%u/%u src_states=0x%X/0x%X/0x%X/0x%X eff_states=0x%X/0x%X/0x%X/0x%X "
            "has_exp=%u has_react=%u has_tc=%u ptrs=%p/%p/%p/%p/%p rec_us=%.1f\n",
            static_cast<unsigned long long>(seq),
            modeLabel,
            static_cast<unsigned>(dispatchSucceeded ? FFX_API_RETURN_OK : dispatchErr),
            renderW, renderH, upscaleW, upscaleH,
            ctx->createFlags,
            src->flags & kFfxApiUpscaleDispatchFlagsPcMask,
            probeResetUsed ? 1u : 0u,
            static_cast<double>(probePreExp),
            static_cast<double>(probeDtMs),
            static_cast<double>(probeNear),
            static_cast<double>(probeFar),
            static_cast<double>(probeJitterX),
            static_cast<double>(probeJitterY),
            static_cast<double>(probeMvScaleX),
            static_cast<double>(probeMvScaleY),
            forceCommon ? 1u : 0u,
            usingScratchOutput ? 1u : 0u,
            static_cast<unsigned>(colorDesc.Format),
            static_cast<unsigned>(depthDesc.Format),
            static_cast<unsigned>(mvDesc.Format),
            static_cast<unsigned>(expDesc.Format),
            static_cast<unsigned>(reactDesc.Format),
            static_cast<unsigned>(outputDesc.Format),
            colorFfxState, depthFfxState, mvFfxState, outputFfxState,
            probeEffColorState, probeEffDepthState, probeEffMvState, probeEffOutState,
            nativeExposure ? 1u : 0u,
            nativeReactive ? 1u : 0u,
            nativeTc ? 1u : 0u,
            static_cast<const void*>(nativeColor.Get()),
            static_cast<const void*>(nativeDepth.Get()),
            static_cast<const void*>(nativeMv.Get()),
            static_cast<const void*>(nativeExposure.Get()),
            static_cast<const void*>(nativeOutput.Get()),
            recUs);
        AppendPassProbeLogLine(ctx->passProbeLogPath, line);
    }

    if (dispatchSucceeded) {
        bool forceFlush = false;
        g_telemetry.usedScratchCopy.store(usingScratchOutput ? 1u : 0u, std::memory_order_relaxed);
        if (usedPcSdk) {
            g_telemetry.dispatchSdkOk.fetch_add(1u, std::memory_order_relaxed);
        } else if (bypassUsed) {
            const uint64_t prev = g_telemetry.dispatchBypassOk.fetch_add(1u, std::memory_order_relaxed);
            forceFlush = (prev == 0u);
        } else {
            const uint64_t prev = g_telemetry.dispatchFallbackOk.fetch_add(1u, std::memory_order_relaxed);
            forceFlush = (prev == 0u);
        }
        if (notifier) {
            notifier->OnExternalUpscaleOutput(
                nativeColor.Get(),
                nativeOutput.Get(),
                outputDesc.Format,
                upscaleW,
                upscaleH,
                nullptr);
        }
        FlushAfterDispatch(forceFlush);
        return FFX_API_RETURN_OK;
    }

    g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
    RecordTelemetryError(dispatchErr, dispatchFailStage);
    FlushAfterDispatch(true);
    return dispatchErr;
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

void OnProcessAttach() noexcept
{
    InitializeFsrControlConfig();
    g_telemetry.attached.store(1u, std::memory_order_relaxed);
    WriteAttachTelemetryOnce();
}

} // namespace pc_compat::ffx_xbox

extern "C" {

ffxReturnCode_t ffxConfigure(ffxContext* context, const ffxConfigureDescHeader* desc)
{
    return pc_compat::ffx_xbox::ShimFfxConfigure(context, desc);
}

ffxReturnCode_t ffxCreateContext(
    ffxContext* context,
    ffxCreateContextDescHeader* desc,
    const ffxAllocationCallbacks* memCb)
{
    return pc_compat::ffx_xbox::ShimFfxCreateContext(context, desc, memCb);
}

ffxReturnCode_t ffxDestroyContext(ffxContext* context, const ffxAllocationCallbacks* memCb)
{
    return pc_compat::ffx_xbox::ShimFfxDestroyContext(context, memCb);
}

ffxReturnCode_t ffxDispatch(ffxContext* context, const ffxDispatchDescHeader* desc)
{
    return pc_compat::ffx_xbox::ShimFfxDispatch(context, desc);
}

ffxReturnCode_t ffxQuery(ffxContext* context, ffxQueryDescHeader* desc)
{
    return pc_compat::ffx_xbox::ShimFfxQuery(context, desc);
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        ::DisableThreadLibraryCalls(instance);
        pc_compat::ffx_xbox::OnProcessAttach();
    } else if (reason == DLL_PROCESS_DETACH) {
        pc_compat::ffx_xbox::LogShimTelemetrySummary("process_detach");
    }
    return TRUE;
}

