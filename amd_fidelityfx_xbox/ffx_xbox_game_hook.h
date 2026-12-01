#pragma once

#include <cstdint>
#include "../common/title_hooks_abi.h"
#include "ffx_xbox_control.h"

namespace pc_compat::ffx_xbox {

struct FsrRuntimeConfigSnapshot {
    FsrControlMode   mode = FsrControlMode::Auto;
    FsrQualityPreset quality = FsrQualityPreset::Quality;
    FsrQualityPreset bootQuality = FsrQualityPreset::Quality;
    bool             bootQualityLocked = false;
    bool             forceFallback = false;
    bool             hookGame = true;
    float            sharpnessOverride = -1.0f; // < 0 means game default
    uint32_t         rtPoolPages = 0u;          // active RT pool pages (64 KiB each)
    bool             rtPoolHookInstalled = false;
};

// Pure kernel32-only config loader (safe inside DllMain): reads optional INI file
// (PC_COMPAT_UPSCALER_CONFIG or <exeDir>/pc_compat_upscaler.ini) then applies
// environment variable overrides (PC_COMPAT_UPSCALER_MODE, PC_COMPAT_UPSCALER_QUALITY,
// PC_COMPAT_FSR_SHARPNESS, PC_COMPAT_FSR_XBOX_FORCE_FALLBACK,
// PC_COMPAT_FSR_XBOX_HOOK_GAME, PC_COMPAT_FSR_RT_POOL_MB).
void InitializeFsrControlConfig() noexcept;

// Registers an optional title-specific FFX hook table (supplied by a title hooks DLL)
// and attempts to install title selection/RT-pool hooks if hook_game is enabled.
bool RegisterFfxTitleHooks(const BoxPcXsFfxTitleHooksV1* hooks) noexcept;

// Lazily loads PC_COMPAT_TITLE_HOOKS_DLL outside DllMain (at most once) and
// registers its FFX hook table when present.
void EnsureFfxTitleHooksLoadedOutsideDllMain() noexcept;

const BoxPcXsFfxTitleHooksV1* GetRegisteredFfxTitleHooks() noexcept;

// Safe inside DllMain: initializes config and installs already-registered hooks
// (never calls LoadLibrary inside DllMain).
bool TryInstallGameFsrSelectionHook() noexcept;

// Restores original patched bytes on explicit FreeLibrary detach.
void UninstallGameFsrSelectionHook() noexcept;

bool IsGameFsrSelectionHookInstalled() noexcept;
bool IsGameRtPoolHookInstalled() noexcept;
uint32_t GetActiveRtPoolPages() noexcept;

// Tracks the boot-allocated max render and display bounds for safe live downscaling.
void RecordBootRenderResolutionBounds(
    uint32_t maxRenderW,
    uint32_t maxRenderH,
    uint32_t displayW,
    uint32_t displayH) noexcept;
void GetBootRenderResolutionBounds(
    uint32_t& outMaxRenderW,
    uint32_t& outMaxRenderH,
    uint32_t& outDisplayW,
    uint32_t& outDisplayH) noexcept;

FsrRuntimeConfigSnapshot GetFsrRuntimeConfigSnapshot() noexcept;

bool ConsumePendingHistoryReset() noexcept;
void RequestPendingHistoryReset() noexcept;

bool ApplyControlUpdate(const FfxConfigureDescPcCompatControl& ctrl) noexcept;
void UpdateConfiguredQualityPreset(FsrQualityPreset preset) noexcept;

bool SaveCurrentFsrConfigToFile() noexcept;

void CopyConfigPathUtf8(char* outBuf, size_t outCap) noexcept;

// Title-hook-backed internal resolution scale linkage (implemented in ffx_xbox_control.cpp).
bool QueryGameResolutionScaleState(PcCompatFfxResolutionState& outState) noexcept;
bool ApplyGameResolutionScaleLive(
    float renderScale,
    bool persistConfig,
    PcCompatFfxResolutionState* outState) noexcept;
bool ApplyGameQualityPresetLive(
    FsrQualityPreset preset,
    bool persistConfig,
    PcCompatFfxResolutionState* outState) noexcept;
bool TryGetLiveOverrideRenderDimensions(uint32_t& outW, uint32_t& outH) noexcept;

} // namespace pc_compat::ffx_xbox
