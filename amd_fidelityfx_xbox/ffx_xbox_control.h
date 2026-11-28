#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <cstdint>

#include "ffx_xbox_abi.h"

namespace pc_compat::ffx_xbox {

// Private pc_compat ffx_api descriptor types routed through existing @1 ffxConfigure
// and @5 ffxQuery exports (preserving exact @1..@5 Xbox export ordinal parity),
// alongside direct C helper exports @6..@10 for zero-link GetProcAddress callers.
inline constexpr uint64_t kFfxApiConfigureDescTypePcCompatControl = 0x50434301ull;
inline constexpr uint64_t kFfxApiQueryDescTypePcCompatStatus      = 0x50434302ull;
inline constexpr uint64_t kFfxApiQueryDescTypePcCompatResScale    = 0x50434303ull;
inline constexpr uint64_t kFfxApiConfigureDescTypePcCompatResScale = 0x50434304ull;

enum class FsrControlMode : uint32_t {
    Auto   = 0u, // Activate FSR4 (mode 7) on PC by default
    Fsr    = 1u, // Force FSR4 (mode 7)
    Off    = 2u, // Use game built-in upscaler (mode 6); bypass if mode 7 already active
    Bypass = 3u, // Keep mode 7 active but bypass PC FSR SDK with fast bilinear/copy
};

enum class FsrQualityPreset : uint32_t {
    NativeAA         = 0u, // 1.00x
    Quality          = 1u, // 1.50x (matches retail XSX 0.6667 render scale)
    Balanced         = 2u, // 1.70x
    Performance      = 3u, // 2.00x
    UltraPerformance = 4u, // 3.00x
};

enum FsrControlUpdateMask : uint32_t {
    kFsrControlUpdateMode          = 1u << 0,
    kFsrControlUpdateQuality       = 1u << 1,
    kFsrControlUpdateSharpness     = 1u << 2,
    kFsrControlUpdateForceFallback = 1u << 3,
    kFsrControlUpdateResetHistory  = 1u << 4,
    kFsrControlUpdatePersistConfig = 1u << 5,
};

struct FfxConfigureDescPcCompatControl {
    ffxConfigureDescHeader header;
    uint32_t               structSize;        // sizeof(FfxConfigureDescPcCompatControl)
    uint32_t               updateMask;        // bitmask of FsrControlUpdateMask
    uint32_t               mode;              // FsrControlMode
    uint32_t               qualityPreset;     // FsrQualityPreset (boot-time render target sizing)
    float                  sharpnessOverride; // < 0.0f = use game default; [0.0f, 1.0f] = override
    uint32_t               forceFallback;     // 0 = PC FSR 3.1 SDK, 1 = compute fallback
    uint32_t               resetHistory;      // 1 = trigger one-frame temporal history reset
    uint32_t               reserved;
};

struct FfxQueryDescPcCompatStatus {
    ffxQueryDescHeader header;
    uint32_t           structSize;             // sizeof(FfxQueryDescPcCompatStatus)
    uint32_t           attached;               // 1 if loader shim attached
    uint32_t           gameHookInstalled;      // 1 if optional title gate hooks are armed
    uint32_t           configuredMode;         // FsrControlMode
    uint32_t           configuredQuality;      // FsrQualityPreset
    uint32_t           bootQuality;            // FsrQualityPreset applied at render target init
    uint32_t           qualityRestartRequired; // 1 if configuredQuality != bootQuality after init
    uint32_t           forceFallback;          // 0 or 1
    float              sharpnessOverride;      // < 0.0f = game default
    uint32_t           renderWidth;
    uint32_t           renderHeight;
    uint32_t           displayWidth;
    uint32_t           displayHeight;
    uint32_t           lastError;
    uint64_t           createSdkOk;
    uint64_t           createFallbackOk;
    uint64_t           createFail;
    uint64_t           queryOk;
    uint64_t           dispatchSdkOk;
    uint64_t           dispatchFallbackOk;
    uint64_t           dispatchBypassOk;
    uint64_t           dispatchFail;
    char               lastFailStage[64];
    char               providerName[128];
    char               dllPath[512];
    char               configPath[512];
};

// Title live internal render resolution & RT pool budget snapshot.
// Populated via optional title-specific hooks when registered.
struct PcCompatFfxResolutionState {
    uint32_t structSize;          // sizeof(PcCompatFfxResolutionState)
    uint32_t globalsValid;        // 1 if title globals were read successfully
    uint32_t liveOverrideActive;  // 1 if a live render-scale override has been written
    uint32_t clampedToBootMax;    // 1 if requested live scale exceeded boot-allocated RT ceiling
    uint32_t renderWidth;         // live internal render width
    uint32_t renderHeight;        // live internal render height
    uint32_t upscaleWidth;        // live upscale output width
    uint32_t upscaleHeight;       // live upscale output height
    uint32_t displayWidth;        // live display width
    uint32_t displayHeight;       // live display height
    uint32_t bootMaxRenderWidth;  // boot-time maxRenderSize.width ceiling
    uint32_t bootMaxRenderHeight; // boot-time maxRenderSize.height ceiling
    float    effectiveScale;      // renderWidth / displayWidth (0.0f if unavailable)
    uint32_t activeQualityPreset; // FsrQualityPreset
    uint32_t rtPoolPages;         // active RT pool pages (64 KiB each)
    uint32_t rtPoolHookInstalled; // 1 if title RT pool hook is armed
};

struct FfxQueryDescPcCompatResScale {
    ffxQueryDescHeader         header;
    PcCompatFfxResolutionState state;
};

struct FfxConfigureDescPcCompatResScale {
    ffxConfigureDescHeader     header;
    uint32_t                   structSize;     // sizeof(FfxConfigureDescPcCompatResScale)
    uint32_t                   useQualityMode; // 1 = use qualityPreset; 0 = use renderScale
    uint32_t                   qualityPreset;  // FsrQualityPreset when useQualityMode != 0
    float                      renderScale;    // (0.25f..1.0f] when useQualityMode == 0
    uint32_t                   persistConfig;  // 1 = persist updated preset to INI
    uint32_t                   reserved;
    PcCompatFfxResolutionState outState;       // populated on success
};

// Exported C API function pointer typedefs on amd_fidelityfx_loader_xbox.dll.
// All functions return 1 on success, 0 on failure (never throw across DLL boundary).
using PfnPcCompatFfxQueryStatus = int(__cdecl*)(FfxQueryDescPcCompatStatus* outStatus);
using PfnPcCompatFfxApplyControl = int(__cdecl*)(const FfxConfigureDescPcCompatControl* ctrl);
using PfnPcCompatFfxQueryResolutionScale = int(__cdecl*)(PcCompatFfxResolutionState* outState);
using PfnPcCompatFfxSetResolutionScale = int(__cdecl*)(
    float renderScale,
    int persistConfig,
    PcCompatFfxResolutionState* outState);
using PfnPcCompatFfxSetQualityPresetLive = int(__cdecl*)(
    uint32_t qualityPreset,
    int persistConfig,
    PcCompatFfxResolutionState* outState);

inline constexpr float FsrQualityPresetToRatio(FsrQualityPreset preset) noexcept
{
    switch (preset) {
    case FsrQualityPreset::NativeAA:         return 1.0f;
    case FsrQualityPreset::Quality:          return 1.5f;
    case FsrQualityPreset::Balanced:         return 1.7f;
    case FsrQualityPreset::Performance:      return 2.0f;
    case FsrQualityPreset::UltraPerformance: return 3.0f;
    default:                                 return 1.5f;
    }
}

inline constexpr const char* FsrQualityPresetName(FsrQualityPreset preset) noexcept
{
    switch (preset) {
    case FsrQualityPreset::NativeAA:         return "native_aa";
    case FsrQualityPreset::Quality:          return "quality";
    case FsrQualityPreset::Balanced:         return "balanced";
    case FsrQualityPreset::Performance:      return "performance";
    case FsrQualityPreset::UltraPerformance: return "ultra_performance";
    default:                                 return "quality";
    }
}

inline constexpr const char* FsrControlModeName(FsrControlMode mode) noexcept
{
    switch (mode) {
    case FsrControlMode::Auto:   return "auto";
    case FsrControlMode::Fsr:    return "fsr";
    case FsrControlMode::Off:    return "off";
    case FsrControlMode::Bypass: return "bypass";
    default:                     return "auto";
    }
}

// Zero-link-dependency helpers for F1 control panel / d3d12_xs HUD integration.
inline bool QueryFsrXboxStatus(FfxQueryDescPcCompatStatus& outStatus) noexcept
{
    outStatus = {};
    outStatus.header.type = kFfxApiQueryDescTypePcCompatStatus;
    outStatus.structSize = static_cast<uint32_t>(sizeof(FfxQueryDescPcCompatStatus));
    HMODULE mod = ::GetModuleHandleW(L"amd_fidelityfx_loader_xbox.dll");
    if (!mod) {
        return false;
    }
    if (auto directFn = reinterpret_cast<PfnPcCompatFfxQueryStatus>(
            ::GetProcAddress(mod, "PcCompatFfxQueryStatus"))) {
        return directFn(&outStatus) != 0;
    }
    auto fn = reinterpret_cast<PfnFfxQuery>(::GetProcAddress(mod, "ffxQuery"));
    if (!fn) {
        return false;
    }
    return fn(nullptr, &outStatus.header) == FFX_API_RETURN_OK;
}

inline bool ApplyFsrXboxControl(const FfxConfigureDescPcCompatControl& ctrl) noexcept
{
    HMODULE mod = ::GetModuleHandleW(L"amd_fidelityfx_loader_xbox.dll");
    if (!mod) {
        return false;
    }
    FfxConfigureDescPcCompatControl copy = ctrl;
    copy.header.type = kFfxApiConfigureDescTypePcCompatControl;
    copy.header.pNext = nullptr;
    copy.structSize = static_cast<uint32_t>(sizeof(FfxConfigureDescPcCompatControl));
    if (auto directFn = reinterpret_cast<PfnPcCompatFfxApplyControl>(
            ::GetProcAddress(mod, "PcCompatFfxApplyControl"))) {
        return directFn(&copy) != 0;
    }
    auto fn = reinterpret_cast<PfnFfxConfigure>(::GetProcAddress(mod, "ffxConfigure"));
    if (!fn) {
        return false;
    }
    return fn(nullptr, &copy.header) == FFX_API_RETURN_OK;
}

inline bool QueryFsrXboxResolutionScale(PcCompatFfxResolutionState& outState) noexcept
{
    outState = {};
    outState.structSize = static_cast<uint32_t>(sizeof(PcCompatFfxResolutionState));
    HMODULE mod = ::GetModuleHandleW(L"amd_fidelityfx_loader_xbox.dll");
    if (!mod) {
        return false;
    }
    if (auto directFn = reinterpret_cast<PfnPcCompatFfxQueryResolutionScale>(
            ::GetProcAddress(mod, "PcCompatFfxQueryResolutionScale"))) {
        return directFn(&outState) != 0;
    }
    auto fn = reinterpret_cast<PfnFfxQuery>(::GetProcAddress(mod, "ffxQuery"));
    if (!fn) {
        return false;
    }
    FfxQueryDescPcCompatResScale q{};
    q.header.type = kFfxApiQueryDescTypePcCompatResScale;
    q.state.structSize = static_cast<uint32_t>(sizeof(PcCompatFfxResolutionState));
    if (fn(nullptr, &q.header) != FFX_API_RETURN_OK) {
        return false;
    }
    outState = q.state;
    return true;
}

inline bool SetFsrXboxResolutionScale(
    float renderScale,
    bool persistConfig,
    PcCompatFfxResolutionState* outState = nullptr) noexcept
{
    HMODULE mod = ::GetModuleHandleW(L"amd_fidelityfx_loader_xbox.dll");
    if (!mod) {
        return false;
    }
    if (auto directFn = reinterpret_cast<PfnPcCompatFfxSetResolutionScale>(
            ::GetProcAddress(mod, "PcCompatFfxSetResolutionScale"))) {
        return directFn(renderScale, persistConfig ? 1 : 0, outState) != 0;
    }
    auto fn = reinterpret_cast<PfnFfxConfigure>(::GetProcAddress(mod, "ffxConfigure"));
    if (!fn) {
        return false;
    }
    FfxConfigureDescPcCompatResScale cfg{};
    cfg.header.type = kFfxApiConfigureDescTypePcCompatResScale;
    cfg.structSize = static_cast<uint32_t>(sizeof(FfxConfigureDescPcCompatResScale));
    cfg.useQualityMode = 0u;
    cfg.renderScale = renderScale;
    cfg.persistConfig = persistConfig ? 1u : 0u;
    cfg.outState.structSize = static_cast<uint32_t>(sizeof(PcCompatFfxResolutionState));
    if (fn(nullptr, &cfg.header) != FFX_API_RETURN_OK) {
        return false;
    }
    if (outState) {
        *outState = cfg.outState;
    }
    return true;
}

inline bool SetFsrXboxQualityPresetLive(
    FsrQualityPreset preset,
    bool persistConfig,
    PcCompatFfxResolutionState* outState = nullptr) noexcept
{
    HMODULE mod = ::GetModuleHandleW(L"amd_fidelityfx_loader_xbox.dll");
    if (!mod) {
        return false;
    }
    if (auto directFn = reinterpret_cast<PfnPcCompatFfxSetQualityPresetLive>(
            ::GetProcAddress(mod, "PcCompatFfxSetQualityPresetLive"))) {
        return directFn(static_cast<uint32_t>(preset), persistConfig ? 1 : 0, outState) != 0;
    }
    auto fn = reinterpret_cast<PfnFfxConfigure>(::GetProcAddress(mod, "ffxConfigure"));
    if (!fn) {
        return false;
    }
    FfxConfigureDescPcCompatResScale cfg{};
    cfg.header.type = kFfxApiConfigureDescTypePcCompatResScale;
    cfg.structSize = static_cast<uint32_t>(sizeof(FfxConfigureDescPcCompatResScale));
    cfg.useQualityMode = 1u;
    cfg.qualityPreset = static_cast<uint32_t>(preset);
    cfg.persistConfig = persistConfig ? 1u : 0u;
    cfg.outState.structSize = static_cast<uint32_t>(sizeof(PcCompatFfxResolutionState));
    if (fn(nullptr, &cfg.header) != FFX_API_RETURN_OK) {
        return false;
    }
    if (outState) {
        *outState = cfg.outState;
    }
    return true;
}

} // namespace pc_compat::ffx_xbox
