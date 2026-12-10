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
#include "../common/win32_module_pinning.h"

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
    std::atomic<uint32_t> rtPoolOverrideMb{0u}; // 0 = auto
    std::atomic<uint32_t> activeRtPoolPages{0u};
    std::atomic<bool>     rtPoolHookInstalled{false};
    std::atomic<uint32_t> bootMaxRenderW{0u};
    std::atomic<uint32_t> bootMaxRenderH{0u};
    std::atomic<uint32_t> bootDisplayW{0u};
    std::atomic<uint32_t> bootDisplayH{0u};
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
    if (pc_compat::detail::EqualsIgnoreCaseAscii(t, "auto")) {
        outMode = FsrControlMode::Auto;
        return true;
    }
    pc_compat::UpscalerMode commonMode = pc_compat::UpscalerMode::Off;
    if (pc_compat::ParseUpscalerMode(t, commonMode)) {
        outMode = (commonMode == pc_compat::UpscalerMode::FSR)
            ? FsrControlMode::Fsr
            : FsrControlMode::Off;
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
// as well as SDK names (native_aa, ultra_performance) and 0..4.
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
    if (pc_compat::detail::EqualsIgnoreCaseAscii(key, "upscalerMode")) {
        FsrControlMode m = FsrControlMode::Auto;
        if (ParseModeString(val, m)) {
            g_ctrl.mode.store(static_cast<uint32_t>(m), std::memory_order_relaxed);
        }
        return;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(key, "upscalerQuality")) {
        FsrQualityPreset q = FsrQualityPreset::Quality;
        if (ParseQualityString(val, q)) {
            g_ctrl.quality.store(static_cast<uint32_t>(q), std::memory_order_relaxed);
            if (!g_ctrl.bootQualityLocked.load(std::memory_order_relaxed)) {
                g_ctrl.bootQuality.store(static_cast<uint32_t>(q), std::memory_order_relaxed);
            }
        }
        return;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(key, "fsrSharpness")) {
        if (pc_compat::detail::EqualsIgnoreCaseAscii(val, "default") ||
            pc_compat::detail::EqualsIgnoreCaseAscii(val, "game") ||
            pc_compat::detail::EqualsIgnoreCaseAscii(val, "auto")) {
            StoreSharpnessOverride(-1.0f);
        } else {
            float f = 0.0f;
            const auto res = std::from_chars(val.data(), val.data() + val.size(), f);
            if (res.ec == std::errc{} && res.ptr == val.data() + val.size()) {
                StoreSharpnessOverride(f);
            }
        }
        return;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(key, "forceFallback")) {
        bool b = false;
        if (pc_compat::ParseBoolValue(val, b)) {
            g_ctrl.forceFallback.store(b, std::memory_order_relaxed);
        }
        return;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(key, "hookGame")) {
        bool b = true;
        if (pc_compat::ParseBoolValue(val, b)) {
            g_ctrl.hookGame.store(b, std::memory_order_relaxed);
        }
        return;
    }
    if (pc_compat::detail::EqualsIgnoreCaseAscii(key, "rtPoolOverrideMb")) {
        unsigned long mb = 0ul;
        const auto res = std::from_chars(val.data(), val.data() + val.size(), mb, 10);
        if (res.ec == std::errc{} && res.ptr == val.data() + val.size() && (mb == 0ul || (mb >= 297ul && mb <= 1008ul))) {
            g_ctrl.rtPoolOverrideMb.store(static_cast<uint32_t>(mb), std::memory_order_relaxed);
        }
        return;
    }
}

const std::wstring& GetConfigPath() noexcept
{
    static const std::wstring path = pc_compat::ResolveConfigFilePath();
    return path;
}

void LoadIniFileIfPresent() noexcept
{
    try {
        std::string ini;
        bool exists = false;
        if (!pc_compat::detail::ReadConfigIniFile(GetConfigPath(), ini, exists) || !exists) {
            return;
        }
        bool hasUpscalerSharpness = false;
        std::string_view legacySharpness;
        pc_compat::detail::ForEachIniEntry(
            ini, true,
            [&](std::string_view section, std::string_view key, std::string_view val) noexcept {
                using pc_compat::detail::EqualsIgnoreCaseAscii;
                const bool isSharpness = EqualsIgnoreCaseAscii(key, "fsrSharpness");
                if (EqualsIgnoreCaseAscii(section, "Upscaler")) {
                    hasUpscalerSharpness |= isSharpness;
                    ApplyConfigKeyValue(key, val);
                } else if (isSharpness &&
                           (section.empty() || EqualsIgnoreCaseAscii(section, "Launcher"))) {
                    legacySharpness = val;
                }
            });
        if (!hasUpscalerSharpness) {
            ApplyConfigKeyValue("fsrSharpness", legacySharpness);
        }
    } catch (...) {
        // Invalid or unavailable persisted settings leave the built-in defaults.
    }
}

void LoadEnvVar(const wchar_t* name, std::string_view keyName) noexcept
{
    std::wstring raw;
    if (!pc_compat::detail::ReadEnvWide(name, raw)) {
        return;
    }
    const std::string ascii = pc_compat::detail::WideToAsciiLossy(raw);
    const std::string_view trimmed = pc_compat::detail::TrimAscii(ascii);
    // CLI "Auto" defers to the persisted mode, as it does for the other runtime readers.
    if (keyName != "upscalerMode" || !pc_compat::detail::EqualsIgnoreCaseAscii(trimmed, "Auto")) {
        ApplyConfigKeyValue(keyName, trimmed);
    }
}

} // namespace

void InitializeFsrControlConfig() noexcept
{
    static const bool initialized = []() noexcept {
        LoadIniFileIfPresent();
        LoadEnvVar(L"PC_COMPAT_UPSCALER_MODE", "upscalerMode");
        LoadEnvVar(L"PC_COMPAT_UPSCALER_QUALITY", "upscalerQuality");
        LoadEnvVar(L"PC_COMPAT_FSR_SHARPNESS", "fsrSharpness");
        LoadEnvVar(L"PC_COMPAT_FSR_XBOX_FORCE_FALLBACK", "forceFallback");
        LoadEnvVar(L"PC_COMPAT_FSR_XBOX_HOOK_GAME", "hookGame");
        LoadEnvVar(L"PC_COMPAT_FSR_RT_POOL_MB", "rtPoolOverrideMb");
        if (IsBenchmarkUpscalerLockedOff()) {
            g_ctrl.mode.store(static_cast<uint32_t>(FsrControlMode::Off), std::memory_order_relaxed);
            g_ctrl.hookGame.store(false, std::memory_order_relaxed);
        }
        return true;
    }();
    (void)initialized;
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
    if (!pc_compat::runtime_context::TitleModule()) {
        return false;
    }
    if (g_titleHooks.load(std::memory_order_relaxed) == hooks) {
        return true;
    }
    if (!pc_compat::PinModuleContainingAddress(&g_ffxHostApi)) {
        return false;
    }
    const bool installed = !hooks->tryInstall || hooks->tryInstall(&g_ffxHostApi) != 0;
    g_titleHooks.store(hooks, std::memory_order_release);
    return installed;
}

void EnsureFfxTitleHooksLoadedOutsideDllMain() noexcept
{
    if (g_titleHooks.load(std::memory_order_acquire) != nullptr) {
        return;
    }
    if (!pc_compat::runtime_context::TitleModule()) {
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
        return SaveCurrentFsrConfigToFile(mask);
    }
    return true;
}

bool SaveCurrentFsrConfigToFile(uint32_t mask) noexcept
{
    if (IsBenchmarkUpscalerLockedOff()) {
        return false;
    }
    try {
        const auto snap = GetFsrRuntimeConfigSnapshot();
        std::string changes = "[Upscaler]\n";
        // Persist only the explicitly changed keys. A launch-time override of RT pool size,
        // quality, or sharpness must not leak to disk when a different setting changes.
        if ((mask & kFsrControlUpdateMode) != 0u) {
            changes.append("upscalerMode=").append(FsrControlModeName(snap.mode)).append("\n");
        }
        if ((mask & kFsrControlUpdateQuality) != 0u) {
            changes.append("upscalerQuality=").append(
                pc_compat::UpscalerQualityToString(static_cast<pc_compat::UpscalerQuality>(snap.quality)))
                .append("\n");
        }
        if ((mask & kFsrControlUpdateSharpness) != 0u) {
            changes.append("fsrSharpness=");
            if (snap.sharpnessOverride < 0.0f) {
                changes.append("default");
            } else {
                char number[16]{};
                const auto [end, error] = std::to_chars(number, number + sizeof(number),
                    snap.sharpnessOverride, std::chars_format::fixed, 6);
                if (error != std::errc{}) return false;
                changes.append(number, end);
            }
            changes.push_back('\n');
        }
        if ((mask & kFsrControlUpdateForceFallback) != 0u) {
            changes.append(snap.forceFallback ? "forceFallback=1\n" : "forceFallback=0\n");
        }
        const auto& path = GetConfigPath();
        return !path.empty() && pc_compat::SaveConfigIni(changes, &path);
    } catch (...) {
        return false;
    }
}

void CopyConfigPathUtf8(char* outBuf, size_t outCap) noexcept
{
    if (!outBuf || outCap == 0u) {
        return;
    }
    outBuf[0] = '\0';
    const auto& path = GetConfigPath();
    if (path.empty()) {
        std::snprintf(outBuf, outCap, "none");
        return;
    }
    const int n = ::WideCharToMultiByte(
        CP_UTF8, 0u, path.c_str(), -1, outBuf, static_cast<int>(outCap), nullptr, nullptr);
    if (n <= 0) {
        std::snprintf(outBuf, outCap, "none");
    }
}

} // namespace pc_compat::ffx_xbox
