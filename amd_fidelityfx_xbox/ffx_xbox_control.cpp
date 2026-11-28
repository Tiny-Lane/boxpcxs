#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "ffx_xbox_control.h"
#include "ffx_xbox_game_hook.h"
#include "ffx_xbox_runtime.h"

namespace pc_compat::ffx_xbox {

namespace {

constexpr uint32_t kMinSafeRenderWidth  = 320u;
constexpr uint32_t kMinSafeRenderHeight = 180u;
constexpr uint32_t kMaxSaneDimension    = 8192u;
constexpr float    kMinRenderScale      = 0.25f;
constexpr float    kMaxRenderScale      = 1.00f;

struct LiveResOverrideState {
    std::atomic<bool>     active{false};
    std::atomic<bool>     clamped{false};
    std::atomic<uint32_t> width{0u};
    std::atomic<uint32_t> height{0u};
};

LiveResOverrideState g_liveRes{};

bool IsSaneDim(uint32_t v) noexcept
{
    return v >= kMinSafeRenderHeight && v <= kMaxSaneDimension;
}

uint32_t AlignEvenDimension(uint32_t v, uint32_t minVal, uint32_t maxVal) noexcept
{
    if (maxVal < minVal) {
        return maxVal;
    }
    uint32_t clamped = std::clamp(v, minVal, maxVal);
    if (clamped >= 2u) {
        clamped &= ~1u;
    }
    if (clamped < minVal) {
        clamped = minVal;
    }
    if (clamped > maxVal) {
        clamped = maxVal;
    }
    return std::max<uint32_t>(1u, clamped);
}

FsrQualityPreset ClosestQualityPresetForScale(float scale) noexcept
{
    if (!std::isfinite(scale) || scale <= 0.0f) {
        return FsrQualityPreset::Quality;
    }
    const float ratio = 1.0f / std::clamp(scale, kMinRenderScale, kMaxRenderScale);
    if (ratio <= 1.25f) {
        return FsrQualityPreset::NativeAA;
    }
    if (ratio <= 1.60f) {
        return FsrQualityPreset::Quality;
    }
    if (ratio <= 1.85f) {
        return FsrQualityPreset::Balanced;
    }
    if (ratio <= 2.50f) {
        return FsrQualityPreset::Performance;
    }
    return FsrQualityPreset::UltraPerformance;
}

} // namespace

bool QueryGameResolutionScaleState(PcCompatFfxResolutionState& outState) noexcept
{
    EnsureFfxTitleHooksLoadedOutsideDllMain();
    outState = {};
    outState.structSize = static_cast<uint32_t>(sizeof(PcCompatFfxResolutionState));

    const FsrRuntimeConfigSnapshot cfg = GetFsrRuntimeConfigSnapshot();
    outState.activeQualityPreset = static_cast<uint32_t>(cfg.quality);
    outState.rtPoolPages = GetActiveRtPoolPages();
    outState.rtPoolHookInstalled = IsGameRtPoolHookInstalled() ? 1u : 0u;
    outState.liveOverrideActive = g_liveRes.active.load(std::memory_order_acquire) ? 1u : 0u;
    outState.clampedToBootMax = g_liveRes.clamped.load(std::memory_order_acquire) ? 1u : 0u;

    uint32_t bootMaxW = 0u;
    uint32_t bootMaxH = 0u;
    uint32_t bootDispW = 0u;
    uint32_t bootDispH = 0u;
    GetBootRenderResolutionBounds(bootMaxW, bootMaxH, bootDispW, bootDispH);
    outState.bootMaxRenderWidth = bootMaxW;
    outState.bootMaxRenderHeight = bootMaxH;

    const BoxPcXsFfxTitleHooksV1* th = GetRegisteredFfxTitleHooks();
    BoxPcXsFfxResGlobalsV1 globals{};
    globals.structSize = static_cast<uint32_t>(sizeof(BoxPcXsFfxResGlobalsV1));
    const bool hasTitleGlobals =
        (th && th->queryResolutionGlobals && th->queryResolutionGlobals(&globals) != 0);
    if (!hasTitleGlobals) {
        outState.renderWidth = g_liveRes.width.load(std::memory_order_acquire);
        outState.renderHeight = g_liveRes.height.load(std::memory_order_acquire);
        outState.displayWidth = bootDispW;
        outState.displayHeight = bootDispH;
        outState.upscaleWidth = bootDispW;
        outState.upscaleHeight = bootDispH;
        if (outState.renderWidth > 0u && outState.displayWidth > 0u) {
            outState.effectiveScale =
                static_cast<float>(outState.renderWidth) / static_cast<float>(outState.displayWidth);
        }
        return true;
    }

    const uint32_t rw = globals.renderWidth;
    const uint32_t rh = globals.renderHeight;
    const uint32_t uw = globals.upscaleWidth;
    const uint32_t uh = globals.upscaleHeight;
    const uint32_t dw = globals.displayWidth;
    const uint32_t dh = globals.displayHeight;

    if (globals.globalsValid != 0u) {
        outState.globalsValid = 1u;
        outState.renderWidth = rw;
        outState.renderHeight = rh;
    }
    if (uw > 0u && uh > 0u) {
        outState.upscaleWidth = uw;
        outState.upscaleHeight = uh;
    }
    if (dw > 0u && dh > 0u) {
        outState.displayWidth = dw;
        outState.displayHeight = dh;
    }

    const uint32_t refDispW = IsSaneDim(dw) ? dw : (IsSaneDim(uw) ? uw : bootDispW);
    const uint32_t refDispH = IsSaneDim(dh) ? dh : (IsSaneDim(uh) ? uh : bootDispH);

    // Seed boot bounds lazily if the game initialized resolution before FSR4 created targets.
    if (bootMaxW == 0u && IsSaneDim(rw) && IsSaneDim(rh)) {
        RecordBootRenderResolutionBounds(rw, rh, refDispW, refDispH);
        GetBootRenderResolutionBounds(bootMaxW, bootMaxH, bootDispW, bootDispH);
        outState.bootMaxRenderWidth = bootMaxW;
        outState.bootMaxRenderHeight = bootMaxH;
    }

    if (IsSaneDim(rw) && IsSaneDim(refDispW)) {
        outState.effectiveScale =
            static_cast<float>(rw) / static_cast<float>(refDispW);
    }
    return true;
}

bool ApplyGameResolutionScaleLive(
    float renderScale,
    bool persistConfig,
    PcCompatFfxResolutionState* outState) noexcept
{
    if (!std::isfinite(renderScale) || renderScale <= 0.0f) {
        return false;
    }
    const float clampedScale = std::clamp(renderScale, kMinRenderScale, kMaxRenderScale);
    const FsrQualityPreset mappedPreset = ClosestQualityPresetForScale(clampedScale);
    UpdateConfiguredQualityPreset(mappedPreset);

    PcCompatFfxResolutionState cur{};
    (void)QueryGameResolutionScaleState(cur);

    const BoxPcXsFfxTitleHooksV1* th = GetRegisteredFfxTitleHooks();
    if (th && th->writeInternalRenderResolution && cur.globalsValid != 0u) {
        const uint32_t refDispW = IsSaneDim(cur.displayWidth)
            ? cur.displayWidth
            : (IsSaneDim(cur.upscaleWidth) ? cur.upscaleWidth : cur.renderWidth);
        const uint32_t refDispH = IsSaneDim(cur.displayHeight)
            ? cur.displayHeight
            : (IsSaneDim(cur.upscaleHeight) ? cur.upscaleHeight : cur.renderHeight);

        if (IsSaneDim(refDispW) && IsSaneDim(refDispH)) {
            const uint32_t maxW = IsSaneDim(cur.bootMaxRenderWidth)
                ? std::min(cur.bootMaxRenderWidth, refDispW)
                : (IsSaneDim(cur.renderWidth) ? std::min(cur.renderWidth, refDispW) : refDispW);
            const uint32_t maxH = IsSaneDim(cur.bootMaxRenderHeight)
                ? std::min(cur.bootMaxRenderHeight, refDispH)
                : (IsSaneDim(cur.renderHeight) ? std::min(cur.renderHeight, refDispH) : refDispH);

            const uint32_t desiredW = static_cast<uint32_t>(
                std::lround(static_cast<double>(refDispW) * static_cast<double>(clampedScale)));
            const uint32_t desiredH = static_cast<uint32_t>(
                std::lround(static_cast<double>(refDispH) * static_cast<double>(clampedScale)));

            const bool wasClamped = (desiredW > maxW) || (desiredH > maxH);
            const uint32_t targetW = AlignEvenDimension(desiredW, kMinSafeRenderWidth, maxW);
            const uint32_t targetH = AlignEvenDimension(desiredH, kMinSafeRenderHeight, maxH);

            if (th->writeInternalRenderResolution(targetW, targetH) != 0) {
                const uint32_t prevW = g_liveRes.width.exchange(targetW, std::memory_order_acq_rel);
                const uint32_t prevH = g_liveRes.height.exchange(targetH, std::memory_order_acq_rel);
                g_liveRes.clamped.store(wasClamped, std::memory_order_release);
                g_liveRes.active.store(true, std::memory_order_release);
                if (prevW != targetW || prevH != targetH ||
                    cur.renderWidth != targetW || cur.renderHeight != targetH) {
                    RequestPendingHistoryReset();
                }
            }
        }
    }

    if (persistConfig) {
        (void)SaveCurrentFsrConfigToFile();
    }
    if (outState) {
        (void)QueryGameResolutionScaleState(*outState);
    }
    return true;
}

bool ApplyGameQualityPresetLive(
    FsrQualityPreset preset,
    bool persistConfig,
    PcCompatFfxResolutionState* outState) noexcept
{
    if (static_cast<uint32_t>(preset) > static_cast<uint32_t>(FsrQualityPreset::UltraPerformance)) {
        return false;
    }
    UpdateConfiguredQualityPreset(preset);
    const float ratio = FsrQualityPresetToRatio(preset);
    const float scale = (ratio > 0.0f) ? (1.0f / ratio) : (1.0f / 1.5f);
    // Preserve exact requested preset (ApplyGameResolutionScaleLive maps scale back to preset,
    // so re-store the exact requested preset right after applying the live scale).
    const bool ok = ApplyGameResolutionScaleLive(scale, false, nullptr);
    UpdateConfiguredQualityPreset(preset);
    if (persistConfig) {
        (void)SaveCurrentFsrConfigToFile();
    }
    if (outState) {
        (void)QueryGameResolutionScaleState(*outState);
    }
    return ok;
}

bool TryGetLiveOverrideRenderDimensions(uint32_t& outW, uint32_t& outH) noexcept
{
    if (!g_liveRes.active.load(std::memory_order_acquire)) {
        outW = 0u;
        outH = 0u;
        return false;
    }
    const uint32_t w = g_liveRes.width.load(std::memory_order_acquire);
    const uint32_t h = g_liveRes.height.load(std::memory_order_acquire);
    if (!IsSaneDim(w) || !IsSaneDim(h)) {
        outW = 0u;
        outH = 0u;
        return false;
    }
    outW = w;
    outH = h;
    return true;
}

} // namespace pc_compat::ffx_xbox

namespace {

void SyncUpscalerModeEnvFromControl(pc_compat::ffx_xbox::FsrControlMode mode) noexcept
{
    wchar_t curBuf[64]{};
    const DWORD curLen = ::GetEnvironmentVariableW(
        L"PC_COMPAT_UPSCALER_MODE",
        curBuf,
        static_cast<DWORD>(ARRAYSIZE(curBuf)));
    if (curLen > 0u && curLen < ARRAYSIZE(curBuf)) {
        curBuf[curLen] = L'\0';
        if (_wcsicmp(curBuf, L"DLSS") == 0) {
            return;
        }
    }
    const wchar_t* target =
        (mode == pc_compat::ffx_xbox::FsrControlMode::Off ||
         mode == pc_compat::ffx_xbox::FsrControlMode::Bypass)
            ? L"Off"
            : L"FSR";
    ::SetEnvironmentVariableW(L"PC_COMPAT_UPSCALER_MODE", target);
}

} // namespace

extern "C" {

int __cdecl PcCompatFfxQueryStatus(pc_compat::ffx_xbox::FfxQueryDescPcCompatStatus* outStatus)
{
    if (!outStatus) {
        return 0;
    }
    const uint32_t callerSize = outStatus->structSize;
    std::memset(outStatus, 0, sizeof(*outStatus));
    outStatus->header.type = pc_compat::ffx_xbox::kFfxApiQueryDescTypePcCompatStatus;
    outStatus->structSize = callerSize >= sizeof(*outStatus)
        ? callerSize
        : static_cast<uint32_t>(sizeof(*outStatus));
    return pc_compat::ffx_xbox::ShimFfxQuery(nullptr, &outStatus->header) == FFX_API_RETURN_OK ? 1 : 0;
}

int __cdecl PcCompatFfxApplyControl(const pc_compat::ffx_xbox::FfxConfigureDescPcCompatControl* ctrl)
{
    if (!ctrl) {
        return 0;
    }
    pc_compat::ffx_xbox::FfxConfigureDescPcCompatControl copy = *ctrl;
    copy.header.type = pc_compat::ffx_xbox::kFfxApiConfigureDescTypePcCompatControl;
    copy.header.pNext = nullptr;
    if (copy.structSize < sizeof(copy)) {
        copy.structSize = static_cast<uint32_t>(sizeof(copy));
    }
    const bool reEnablingFsr =
        ((copy.updateMask & pc_compat::ffx_xbox::kFsrControlUpdateMode) != 0u) &&
        (copy.mode == static_cast<uint32_t>(pc_compat::ffx_xbox::FsrControlMode::Auto) ||
         copy.mode == static_cast<uint32_t>(pc_compat::ffx_xbox::FsrControlMode::Fsr));
    if (reEnablingFsr) {
        copy.updateMask |= pc_compat::ffx_xbox::kFsrControlUpdateResetHistory;
        copy.resetHistory = 1u;
    }
    const ffxReturnCode_t rc = pc_compat::ffx_xbox::ShimFfxConfigure(nullptr, &copy.header);
    if (rc == FFX_API_RETURN_OK &&
        (copy.updateMask & pc_compat::ffx_xbox::kFsrControlUpdateMode) != 0u) {
        SyncUpscalerModeEnvFromControl(static_cast<pc_compat::ffx_xbox::FsrControlMode>(copy.mode));
    }
    return rc == FFX_API_RETURN_OK ? 1 : 0;
}

int __cdecl PcCompatFfxQueryResolutionScale(pc_compat::ffx_xbox::PcCompatFfxResolutionState* outState)
{
    if (!outState) {
        return 0;
    }
    return pc_compat::ffx_xbox::QueryGameResolutionScaleState(*outState) ? 1 : 0;
}

int __cdecl PcCompatFfxSetResolutionScale(
    float renderScale,
    int persistConfig,
    pc_compat::ffx_xbox::PcCompatFfxResolutionState* outState)
{
    return pc_compat::ffx_xbox::ApplyGameResolutionScaleLive(
        renderScale, persistConfig != 0, outState) ? 1 : 0;
}

int __cdecl PcCompatFfxSetQualityPresetLive(
    uint32_t qualityPreset,
    int persistConfig,
    pc_compat::ffx_xbox::PcCompatFfxResolutionState* outState)
{
    if (qualityPreset > static_cast<uint32_t>(pc_compat::ffx_xbox::FsrQualityPreset::UltraPerformance)) {
        return 0;
    }
    return pc_compat::ffx_xbox::ApplyGameQualityPresetLive(
        static_cast<pc_compat::ffx_xbox::FsrQualityPreset>(qualityPreset),
        persistConfig != 0,
        outState) ? 1 : 0;
}

int __cdecl PcCompatFfxRegisterTitleHooks(const BoxPcXsFfxTitleHooksV1* hooks)
{
    return pc_compat::ffx_xbox::RegisterFfxTitleHooks(hooks) ? 1 : 0;
}

} // extern "C"
