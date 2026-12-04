#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <string_view>

#include "ffx_xbox_game_hook.h"
#include "../common/pc_compat_config.h"
#include "../common/runtime_context.h"

namespace pc_compat::ffx_xbox {

namespace {

struct ControlState {
    std::atomic<uint32_t> mode{static_cast<uint32_t>(FsrControlMode::Auto)};
    std::atomic<uint32_t> quality{static_cast<uint32_t>(FsrQualityPreset::Quality)};
    std::atomic<uint32_t> bootQuality{static_cast<uint32_t>(FsrQualityPreset::Quality)};
    std::atomic<bool>     bootQualityLocked{false};
    std::atomic<bool>     forceFallback{false};
    std::atomic<bool>     hookGame{true};
    std::atomic<uint32_t> sharpnessBits{0xBF800000u}; // -1.0f = game default
    std::atomic<bool>     pendingHistoryReset{false};
    std::atomic<bool>     initialized{false};
    std::atomic<uint32_t> rtPoolOverrideMb{0u}; // 0 = auto
    std::atomic<uint32_t> activeRtPoolPages{0u};
    std::atomic<bool>     rtPoolHookInstalled{false};
    std::atomic<uint32_t> bootMaxRenderW{0u};
    std::atomic<uint32_t> bootMaxRenderH{0u};
    std::atomic<uint32_t> bootDisplayW{0u};
    std::atomic<uint32_t> bootDisplayH{0u};
    std::mutex            configFileMutex;
    wchar_t               configPathW[1024]{};
};

ControlState g_ctrl{};

bool IsBenchmarkUpscalerLockedOff() noexcept
{
    static const bool locked = [] {
        wchar_t value[2]{};
        return ::GetEnvironmentVariableW(L"PC_COMPAT_BENCHMARK_UPSCALER_OFF", value, 2u) == 1u &&
            value[0] == L'1';
    }();
    return locked;
}

std::mutex                                  g_titleHooksMutex;
std::atomic<const BoxPcXsFfxTitleHooksV1*>  g_titleHooks{nullptr};
std::atomic<bool>                           g_titleHooksEnvProbed{false};

void __cdecl HostGetConfig(BoxPcXsFfxConfigViewV1* outConfig) noexcept
{
    if (!outConfig) {
        return;
    }
    outConfig->structSize = static_cast<uint32_t>(sizeof(BoxPcXsFfxConfigViewV1));
    outConfig->mode = g_ctrl.mode.load(std::memory_order_relaxed);
    outConfig->quality = g_ctrl.quality.load(std::memory_order_relaxed);
    outConfig->bootQuality = g_ctrl.bootQuality.load(std::memory_order_relaxed);
    outConfig->bootQualityLocked = g_ctrl.bootQualityLocked.load(std::memory_order_relaxed) ? 1u : 0u;
    outConfig->hookGame = g_ctrl.hookGame.load(std::memory_order_relaxed) ? 1u : 0u;
    outConfig->rtPoolOverrideMb = g_ctrl.rtPoolOverrideMb.load(std::memory_order_relaxed);
    outConfig->activeRtPoolPages = g_ctrl.activeRtPoolPages.load(std::memory_order_acquire);
    outConfig->rtPoolHookInstalled = g_ctrl.rtPoolHookInstalled.load(std::memory_order_acquire) ? 1u : 0u;
}

uint32_t __cdecl HostLockBootQuality() noexcept
{
    const uint32_t preset = g_ctrl.quality.load(std::memory_order_relaxed);
    if (!g_ctrl.bootQualityLocked.exchange(true, std::memory_order_acq_rel)) {
        g_ctrl.bootQuality.store(preset, std::memory_order_relaxed);
    }
    return g_ctrl.bootQuality.load(std::memory_order_relaxed);
}

void __cdecl HostRecordBootBounds(
    uint32_t maxRenderW,
    uint32_t maxRenderH,
    uint32_t displayW,
    uint32_t displayH) noexcept
{
    RecordBootRenderResolutionBounds(maxRenderW, maxRenderH, displayW, displayH);
}

void __cdecl HostSetActiveRtPoolPages(uint32_t pages) noexcept
{
    g_ctrl.activeRtPoolPages.store(pages, std::memory_order_release);
}

void __cdecl HostSetRtPoolHookInstalled(int installed) noexcept
{
    g_ctrl.rtPoolHookInstalled.store(installed != 0, std::memory_order_release);
}

void __cdecl HostRequestHistoryReset() noexcept
{
    RequestPendingHistoryReset();
}

const BoxPcXsFfxHostApiV1 g_ffxHostApi = {
    static_cast<uint32_t>(sizeof(BoxPcXsFfxHostApiV1)),
    &HostGetConfig,
    &HostLockBootQuality,
    &HostRecordBootBounds,
    &HostSetActiveRtPoolPages,
    &HostSetRtPoolHookInstalled,
    &HostRequestHistoryReset,
};

float LoadSharpnessOverride() noexcept
{
    const uint32_t bits = g_ctrl.sharpnessBits.load(std::memory_order_relaxed);
    float v = -1.0f;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

void StoreSharpnessOverride(float v) noexcept
{
    if (!std::isfinite(v) || v < 0.0f) {
        v = -1.0f;
    } else {
        v = std::clamp(v, 0.0f, 1.0f);
    }
    uint32_t bits = 0u;
    std::memcpy(&bits, &v, sizeof(bits));
    g_ctrl.sharpnessBits.store(bits, std::memory_order_relaxed);
}

// Parses case-insensitive upscaler mode values shared with pc_compat_config.h
// (Auto, FSR, Off, plus FFX shim Bypass/Passthrough and numeric/INI forms).
bool ParseModeString(std::string_view text, FsrControlMode& outMode) noexcept
{
    const std::string_view t = pc_compat::detail::TrimAscii(text);
    if (t.empty()) {
        return false;
    }
    pc_compat::UpscalerMode commonMode = pc_compat::UpscalerMode::Off;
    if (pc_compat::ParseUpscalerMode(t, commonMode)) {
        outMode = (commonMode == pc_compat::UpscalerMode::FSR)
            ? FsrControlMode::Fsr
            : FsrControlMode::Off;
        return true;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(t, "auto")) {
        outMode = FsrControlMode::Auto;
        return true;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(t, "fsr3") ||
        pc_compat::detail::EqualsIgnoreCaseAscii(t, "fsr4") ||
        pc_compat::detail::EqualsIgnoreCaseAscii(t, "on")) {
        outMode = FsrControlMode::Fsr;
        return true;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(t, "disabled") ||
        pc_compat::detail::EqualsIgnoreCaseAscii(t, "native_engine")) {
        outMode = FsrControlMode::Off;
        return true;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(t, "bypass") ||
        pc_compat::detail::EqualsIgnoreCaseAscii(t, "passthrough")) {
        outMode = FsrControlMode::Bypass;
        return true;
    }
    return false;
}

// Parses case-insensitive quality presets emitted by pc_compat_settings.ini /
// launch_mapped.ps1 (Native, Quality, Balanced, Performance, UltraPerformance)
// as well as pc_compat_upscaler.ini names (native_aa, ultra_performance) and 0..4.
bool ParseQualityString(std::string_view text, FsrQualityPreset& outQuality) noexcept
{
    const std::string_view t = pc_compat::detail::TrimAscii(text);
    if (t.empty()) {
        return false;
    }
    pc_compat::UpscalerQuality commonQuality = pc_compat::UpscalerQuality::Quality;
    if (pc_compat::ParseUpscalerQuality(t, commonQuality)) {
        switch (commonQuality) {
        case pc_compat::UpscalerQuality::Native:
            outQuality = FsrQualityPreset::NativeAA;
            return true;
        case pc_compat::UpscalerQuality::Quality:
            outQuality = FsrQualityPreset::Quality;
            return true;
        case pc_compat::UpscalerQuality::Balanced:
            outQuality = FsrQualityPreset::Balanced;
            return true;
        case pc_compat::UpscalerQuality::Performance:
            outQuality = FsrQualityPreset::Performance;
            return true;
        case pc_compat::UpscalerQuality::UltraPerformance:
            outQuality = FsrQualityPreset::UltraPerformance;
            return true;
        default:
            break;
        }
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(t, "native_aa") ||
        pc_compat::detail::EqualsIgnoreCaseAscii(t, "nativeaa")) {
        outQuality = FsrQualityPreset::NativeAA;
        return true;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(t, "perf")) {
        outQuality = FsrQualityPreset::Performance;
        return true;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(t, "ultra_perf")) {
        outQuality = FsrQualityPreset::UltraPerformance;
        return true;
    }
    return false;
}

void ApplyConfigKeyValue(std::string_view key, std::string_view val) noexcept
{
    if (key.empty() || val.empty()) {
        return;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(key, "mode")) {
        FsrControlMode m = FsrControlMode::Auto;
        if (ParseModeString(val, m)) {
            g_ctrl.mode.store(static_cast<uint32_t>(m), std::memory_order_relaxed);
        }
        return;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(key, "quality") ||
        pc_compat::detail::EqualsIgnoreCaseAscii(key, "quality_preset")) {
        FsrQualityPreset q = FsrQualityPreset::Quality;
        if (ParseQualityString(val, q)) {
            g_ctrl.quality.store(static_cast<uint32_t>(q), std::memory_order_relaxed);
            if (!g_ctrl.bootQualityLocked.load(std::memory_order_relaxed)) {
                g_ctrl.bootQuality.store(static_cast<uint32_t>(q), std::memory_order_relaxed);
            }
        }
        return;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(key, "sharpness")) {
        if (pc_compat::detail::EqualsIgnoreCaseAscii(val, "default") ||
            pc_compat::detail::EqualsIgnoreCaseAscii(val, "game") ||
            pc_compat::detail::EqualsIgnoreCaseAscii(val, "auto")) {
            StoreSharpnessOverride(-1.0f);
        } else {
            float f = 0.0f;
            const auto res = std::from_chars(val.data(), val.data() + val.size(), f);
            if (res.ec == std::errc{} && res.ptr != val.data()) {
                StoreSharpnessOverride(f);
            }
        }
        return;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(key, "force_fallback")) {
        bool b = false;
        if (pc_compat::ParseBoolValue(val, b)) {
            g_ctrl.forceFallback.store(b, std::memory_order_relaxed);
        }
        return;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(key, "hook_game")) {
        bool b = true;
        if (pc_compat::ParseBoolValue(val, b)) {
            g_ctrl.hookGame.store(b, std::memory_order_relaxed);
        }
        return;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(key, "rt_pool_mb")) {
        unsigned long mb = 0ul;
        const auto res = std::from_chars(val.data(), val.data() + val.size(), mb, 10);
        if (res.ec == std::errc{} && res.ptr != val.data() && mb >= 297ul && mb <= 1008ul) {
            g_ctrl.rtPoolOverrideMb.store(static_cast<uint32_t>(mb), std::memory_order_relaxed);
        }
        return;
    }
}

void ResolveConfigPath() noexcept
{
    wchar_t envBuf[960]{};
    const DWORD envLen = ::GetEnvironmentVariableW(
        L"PC_COMPAT_UPSCALER_CONFIG", envBuf, static_cast<DWORD>(ARRAYSIZE(envBuf)));
    if (envLen > 0u && envLen < ARRAYSIZE(envBuf)) {
        envBuf[envLen] = L'\0';
        std::memcpy(g_ctrl.configPathW, envBuf, (envLen + 1u) * sizeof(wchar_t));
        return;
    }

    wchar_t exeBuf[960]{};
    const DWORD exeLen = pc_compat::runtime_context::TitlePath(exeBuf, static_cast<DWORD>(ARRAYSIZE(exeBuf)));
    if (exeLen == 0u || exeLen >= ARRAYSIZE(exeBuf)) {
        return;
    }
    size_t dirLen = 0u;
    for (size_t i = exeLen; i > 0u; --i) {
        if (exeBuf[i - 1u] == L'\\' || exeBuf[i - 1u] == L'/') {
            dirLen = i;
            break;
        }
    }
    constexpr wchar_t kIniName[] = L"pc_compat_upscaler.ini";
    constexpr size_t kIniLen = ARRAYSIZE(kIniName); // includes null
    if (dirLen > 0u && dirLen + kIniLen <= ARRAYSIZE(g_ctrl.configPathW)) {
        std::memcpy(g_ctrl.configPathW, exeBuf, dirLen * sizeof(wchar_t));
        std::memcpy(g_ctrl.configPathW + dirLen, kIniName, kIniLen * sizeof(wchar_t));
    }
}

void LoadIniFileIfPresent() noexcept
{
    if (g_ctrl.configPathW[0] == L'\0') {
        return;
    }
    pc_compat::detail::ScopedWinHandle h(::CreateFileW(
        g_ctrl.configPathW,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    if (h.handle == INVALID_HANDLE_VALUE) {
        return;
    }
    char buf[4096]{};
    DWORD bytesRead = 0u;
    const BOOL ok = ::ReadFile(h.handle, buf, static_cast<DWORD>(sizeof(buf) - 1u), &bytesRead, nullptr);
    h.Reset();
    if (!ok || bytesRead == 0u) {
        return;
    }
    pc_compat::detail::ForEachIniEntry(
        std::string_view(buf, bytesRead),
        false,
        [](std::string_view section, std::string_view key, std::string_view val) noexcept {
            const bool inFsrSection = section.empty() ||
                pc_compat::detail::EqualsIgnoreCaseAscii(section, "fsr") ||
                pc_compat::detail::EqualsIgnoreCaseAscii(section, "upscaler");
            if (inFsrSection) {
                ApplyConfigKeyValue(key, val);
            }
        });
}

void LoadEnvVar(const wchar_t* name, std::string_view keyName) noexcept
{
    std::wstring raw;
    if (!pc_compat::detail::ReadEnvWide(name, raw)) {
        return;
    }
    const std::string ascii = pc_compat::detail::WideToAsciiLossy(raw);
    const std::string_view trimmed = pc_compat::detail::TrimAscii(ascii);
    if (!trimmed.empty()) {
        ApplyConfigKeyValue(keyName, trimmed);
    }
}

} // namespace

void InitializeFsrControlConfig() noexcept
{
    if (g_ctrl.initialized.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ResolveConfigPath();
    LoadIniFileIfPresent();
    // Environment variables always override INI so launcher CLI flags take precedence.
    // Canonical upscaler env vars shared with pc_compat_config.h (no legacy FSR aliases).
    LoadEnvVar(L"PC_COMPAT_UPSCALER_MODE", "mode");
    LoadEnvVar(L"PC_COMPAT_UPSCALER_QUALITY", "quality");
    LoadEnvVar(L"PC_COMPAT_FSR_SHARPNESS", "sharpness");
    LoadEnvVar(L"PC_COMPAT_FSR_XBOX_FORCE_FALLBACK", "force_fallback");
    LoadEnvVar(L"PC_COMPAT_FSR_XBOX_HOOK_GAME", "hook_game");
    LoadEnvVar(L"PC_COMPAT_FSR_RT_POOL_MB", "rt_pool_mb");
    if (IsBenchmarkUpscalerLockedOff()) {
        g_ctrl.mode.store(static_cast<uint32_t>(FsrControlMode::Off), std::memory_order_relaxed);
        g_ctrl.hookGame.store(false, std::memory_order_relaxed);
    }
}

bool RegisterFfxTitleHooks(const BoxPcXsFfxTitleHooksV1* hooks) noexcept
{
    InitializeFsrControlConfig();
    std::lock_guard<std::mutex> lock(g_titleHooksMutex);
    if (!hooks) {
        if (const BoxPcXsFfxTitleHooksV1* prev = g_titleHooks.exchange(nullptr, std::memory_order_acq_rel)) {
            if (prev->uninstall) {
                prev->uninstall();
            }
        }
        g_ctrl.rtPoolHookInstalled.store(false, std::memory_order_release);
        return true;
    }
    if (hooks->structSize < sizeof(BoxPcXsFfxTitleHooksV1)) {
        return false;
    }
    g_titleHooks.store(hooks, std::memory_order_release);
    if (hooks->tryInstall) {
        return hooks->tryInstall(&g_ffxHostApi) != 0;
    }
    return true;
}

void EnsureFfxTitleHooksLoadedOutsideDllMain() noexcept
{
    if (g_titleHooks.load(std::memory_order_acquire) != nullptr) {
        return;
    }
    if (g_titleHooksEnvProbed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const BoxPcXsTitleHooksV1* table = BoxPcXsLoadTitleHooksFromEnv();
    if (table && table->ffx) {
        (void)RegisterFfxTitleHooks(table->ffx);
    }
}

const BoxPcXsFfxTitleHooksV1* GetRegisteredFfxTitleHooks() noexcept
{
    return g_titleHooks.load(std::memory_order_acquire);
}

bool TryInstallGameFsrSelectionHook() noexcept
{
    InitializeFsrControlConfig();
    const BoxPcXsFfxTitleHooksV1* th = g_titleHooks.load(std::memory_order_acquire);
    if (!th || !th->tryInstall) {
        return false;
    }
    return th->tryInstall(&g_ffxHostApi) != 0;
}

void UninstallGameFsrSelectionHook() noexcept
{
    const BoxPcXsFfxTitleHooksV1* th = g_titleHooks.load(std::memory_order_acquire);
    if (th && th->uninstall) {
        th->uninstall();
    }
    g_ctrl.rtPoolHookInstalled.store(false, std::memory_order_release);
}

bool IsGameFsrSelectionHookInstalled() noexcept
{
    const BoxPcXsFfxTitleHooksV1* th = g_titleHooks.load(std::memory_order_acquire);
    return (th && th->isSelectionHookInstalled) ? (th->isSelectionHookInstalled() != 0) : false;
}

bool IsGameRtPoolHookInstalled() noexcept
{
    const BoxPcXsFfxTitleHooksV1* th = g_titleHooks.load(std::memory_order_acquire);
    if (th && th->isRtPoolHookInstalled) {
        return th->isRtPoolHookInstalled() != 0;
    }
    return g_ctrl.rtPoolHookInstalled.load(std::memory_order_acquire);
}

uint32_t GetActiveRtPoolPages() noexcept
{
    return g_ctrl.activeRtPoolPages.load(std::memory_order_acquire);
}

void RecordBootRenderResolutionBounds(
    uint32_t maxRenderW,
    uint32_t maxRenderH,
    uint32_t displayW,
    uint32_t displayH) noexcept
{
    if (maxRenderW > 0u && maxRenderH > 0u) {
        uint32_t prevW = g_ctrl.bootMaxRenderW.load(std::memory_order_relaxed);
        while (maxRenderW > prevW &&
               !g_ctrl.bootMaxRenderW.compare_exchange_weak(
                   prevW, maxRenderW, std::memory_order_release, std::memory_order_relaxed)) {
        }
        uint32_t prevH = g_ctrl.bootMaxRenderH.load(std::memory_order_relaxed);
        while (maxRenderH > prevH &&
               !g_ctrl.bootMaxRenderH.compare_exchange_weak(
                   prevH, maxRenderH, std::memory_order_release, std::memory_order_relaxed)) {
        }
    }
    if (displayW > 0u && displayH > 0u) {
        g_ctrl.bootDisplayW.store(displayW, std::memory_order_release);
        g_ctrl.bootDisplayH.store(displayH, std::memory_order_release);
    }
}

void GetBootRenderResolutionBounds(
    uint32_t& outMaxRenderW,
    uint32_t& outMaxRenderH,
    uint32_t& outDisplayW,
    uint32_t& outDisplayH) noexcept
{
    outMaxRenderW = g_ctrl.bootMaxRenderW.load(std::memory_order_acquire);
    outMaxRenderH = g_ctrl.bootMaxRenderH.load(std::memory_order_acquire);
    outDisplayW = g_ctrl.bootDisplayW.load(std::memory_order_acquire);
    outDisplayH = g_ctrl.bootDisplayH.load(std::memory_order_acquire);
}

FsrRuntimeConfigSnapshot GetFsrRuntimeConfigSnapshot() noexcept
{
    FsrRuntimeConfigSnapshot snap{};
    snap.mode = static_cast<FsrControlMode>(g_ctrl.mode.load(std::memory_order_relaxed));
    snap.quality = static_cast<FsrQualityPreset>(g_ctrl.quality.load(std::memory_order_relaxed));
    snap.bootQuality = static_cast<FsrQualityPreset>(g_ctrl.bootQuality.load(std::memory_order_relaxed));
    snap.bootQualityLocked = g_ctrl.bootQualityLocked.load(std::memory_order_relaxed);
    snap.forceFallback = g_ctrl.forceFallback.load(std::memory_order_relaxed);
    snap.hookGame = g_ctrl.hookGame.load(std::memory_order_relaxed);
    snap.sharpnessOverride = LoadSharpnessOverride();
    snap.rtPoolPages = g_ctrl.activeRtPoolPages.load(std::memory_order_acquire);
    snap.rtPoolHookInstalled = IsGameRtPoolHookInstalled();
    return snap;
}

bool ConsumePendingHistoryReset() noexcept
{
    return g_ctrl.pendingHistoryReset.exchange(false, std::memory_order_acq_rel);
}

void RequestPendingHistoryReset() noexcept
{
    g_ctrl.pendingHistoryReset.store(true, std::memory_order_release);
}

void UpdateConfiguredQualityPreset(FsrQualityPreset preset) noexcept
{
    const uint32_t raw = static_cast<uint32_t>(preset);
    if (raw > static_cast<uint32_t>(FsrQualityPreset::UltraPerformance)) {
        return;
    }
    g_ctrl.quality.store(raw, std::memory_order_relaxed);
    if (!g_ctrl.bootQualityLocked.load(std::memory_order_relaxed)) {
        g_ctrl.bootQuality.store(raw, std::memory_order_relaxed);
    }
}

bool ApplyControlUpdate(const FfxConfigureDescPcCompatControl& ctrl) noexcept
{
    if (ctrl.structSize < sizeof(FfxConfigureDescPcCompatControl)) {
        return false;
    }
    const uint32_t mask = IsBenchmarkUpscalerLockedOff()
        ? ctrl.updateMask & ~(kFsrControlUpdateMode | kFsrControlUpdatePersistConfig)
        : ctrl.updateMask;
    if ((mask & kFsrControlUpdateMode) != 0u) {
        if (ctrl.mode > static_cast<uint32_t>(FsrControlMode::Bypass)) {
            return false;
        }
        const uint32_t prev = g_ctrl.mode.exchange(ctrl.mode, std::memory_order_relaxed);
        if (prev != ctrl.mode) {
            g_ctrl.pendingHistoryReset.store(true, std::memory_order_release);
        }
    }
    if ((mask & kFsrControlUpdateQuality) != 0u) {
        if (ctrl.qualityPreset > static_cast<uint32_t>(FsrQualityPreset::UltraPerformance)) {
            return false;
        }
        const auto nextPreset = static_cast<FsrQualityPreset>(ctrl.qualityPreset);
        UpdateConfiguredQualityPreset(nextPreset);
        // Smoothly apply live render scale into optional title globals (clamped to boot ceiling).
        (void)ApplyGameQualityPresetLive(nextPreset, false, nullptr);
    }
    if ((mask & kFsrControlUpdateSharpness) != 0u) {
        StoreSharpnessOverride(ctrl.sharpnessOverride);
    }
    if ((mask & kFsrControlUpdateForceFallback) != 0u) {
        const bool nextFb = (ctrl.forceFallback != 0u);
        const bool prevFb = g_ctrl.forceFallback.exchange(nextFb, std::memory_order_relaxed);
        if (prevFb != nextFb) {
            g_ctrl.pendingHistoryReset.store(true, std::memory_order_release);
        }
    }
    if ((mask & kFsrControlUpdateResetHistory) != 0u && ctrl.resetHistory != 0u) {
        g_ctrl.pendingHistoryReset.store(true, std::memory_order_release);
    }
    if ((mask & kFsrControlUpdatePersistConfig) != 0u) {
        (void)SaveCurrentFsrConfigToFile();
    }
    return true;
}

bool SaveCurrentFsrConfigToFile() noexcept
{
    std::lock_guard<std::mutex> lock(g_ctrl.configFileMutex);
    if (g_ctrl.configPathW[0] == L'\0') {
        ResolveConfigPath();
        if (g_ctrl.configPathW[0] == L'\0') {
            return false;
        }
    }
    const FsrRuntimeConfigSnapshot snap = GetFsrRuntimeConfigSnapshot();
    char content[512]{};
    int n = 0;
    if (snap.sharpnessOverride < 0.0f) {
        n = std::snprintf(
            content, sizeof(content),
            "[fsr]\n"
            "mode=%s\n"
            "quality=%s\n"
            "sharpness=default\n"
            "force_fallback=%u\n"
            "hook_game=%u\n",
            FsrControlModeName(snap.mode),
            FsrQualityPresetName(snap.quality),
            snap.forceFallback ? 1u : 0u,
            snap.hookGame ? 1u : 0u);
    } else {
        n = std::snprintf(
            content, sizeof(content),
            "[fsr]\n"
            "mode=%s\n"
            "quality=%s\n"
            "sharpness=%.3f\n"
            "force_fallback=%u\n"
            "hook_game=%u\n",
            FsrControlModeName(snap.mode),
            FsrQualityPresetName(snap.quality),
            static_cast<double>(snap.sharpnessOverride),
            snap.forceFallback ? 1u : 0u,
            snap.hookGame ? 1u : 0u);
    }
    if (n <= 0) {
        return false;
    }
    HANDLE h = ::CreateFileW(
        g_ctrl.configPathW,
        GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    const DWORD byteLen = static_cast<DWORD>(std::min<size_t>(static_cast<size_t>(n), sizeof(content) - 1u));
    DWORD written = 0u;
    const BOOL ok = ::WriteFile(h, content, byteLen, &written, nullptr);
    ::CloseHandle(h);
    return ok != FALSE && written == byteLen;
}

void CopyConfigPathUtf8(char* outBuf, size_t outCap) noexcept
{
    if (!outBuf || outCap == 0u) {
        return;
    }
    outBuf[0] = '\0';
    std::lock_guard<std::mutex> lock(g_ctrl.configFileMutex);
    if (g_ctrl.configPathW[0] == L'\0') {
        std::snprintf(outBuf, outCap, "none");
        return;
    }
    const int n = ::WideCharToMultiByte(
        CP_UTF8, 0u, g_ctrl.configPathW, -1, outBuf, static_cast<int>(outCap), nullptr, nullptr);
    if (n <= 0) {
        std::snprintf(outBuf, outCap, "none");
    }
}

} // namespace pc_compat::ffx_xbox
