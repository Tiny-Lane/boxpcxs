#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include "../../common/pc_compat_config.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

struct ID3D12Device;

namespace pc_compat::translated_shader_cache {

class AsyncPsoCompiler;
class TranslatedPipelineLibrary;

enum class MenuPrewarmState : uint8_t {
    Disabled = 0u,
    Armed = 1u,
    Holding = 2u,
    Settling = 3u,
    Released = 4u,
};

enum class MenuPrewarmReleaseReason : uint8_t {
    None = 0u,
    DisabledByEnv = 1u,
    DisabledTestProcess = 2u,
    WarmFastSkipped = 3u,
    Drained = 4u,
    Entered3d = 5u,
    Timeout = 6u,
    Stalled = 7u,
    UserSkip = 8u,
    Teardown = 9u,
};

[[nodiscard]] inline const char* MenuPrewarmStateName(MenuPrewarmState state) noexcept
{
    switch (state) {
    case MenuPrewarmState::Armed:    return "armed";
    case MenuPrewarmState::Holding:  return "holding";
    case MenuPrewarmState::Settling: return "settling";
    case MenuPrewarmState::Released: return "released";
    case MenuPrewarmState::Disabled:
    default:                         return "disabled";
    }
}

[[nodiscard]] inline const char* MenuPrewarmReleaseReasonName(MenuPrewarmReleaseReason reason) noexcept
{
    switch (reason) {
    case MenuPrewarmReleaseReason::DisabledByEnv:       return "disabled_env";
    case MenuPrewarmReleaseReason::DisabledTestProcess: return "disabled_test";
    case MenuPrewarmReleaseReason::WarmFastSkipped:     return "warm_fast";
    case MenuPrewarmReleaseReason::Drained:             return "drained";
    case MenuPrewarmReleaseReason::Entered3d:           return "entered_3d";
    case MenuPrewarmReleaseReason::Timeout:             return "timeout";
    case MenuPrewarmReleaseReason::Stalled:             return "stalled";
    case MenuPrewarmReleaseReason::UserSkip:            return "user_skip";
    case MenuPrewarmReleaseReason::Teardown:            return "teardown";
    case MenuPrewarmReleaseReason::None:
    default:                                            return "none";
    }
}

struct MenuPrewarmRawProgress {
    uint64_t computeQueued = 0ull;
    uint64_t computeOutstanding = 0ull;
    uint64_t computeReady = 0ull;
    uint64_t computeFailed = 0ull;
    uint64_t computeCancelled = 0ull;
    uint64_t computeCached = 0ull;
    uint64_t computeCompiled = 0ull;

    uint64_t graphicsQueued = 0ull;
    uint64_t graphicsOutstanding = 0ull;
    uint64_t graphicsReady = 0ull;
    uint64_t graphicsFailed = 0ull;
    uint64_t graphicsCancelled = 0ull;
    uint64_t graphicsStale = 0ull;
    uint64_t graphicsCached = 0ull;
    uint64_t graphicsCompiled = 0ull;
};

struct MenuPrewarmSnapshot {
    MenuPrewarmState state = MenuPrewarmState::Disabled;
    MenuPrewarmReleaseReason releaseReason = MenuPrewarmReleaseReason::None;
    bool holdingInput = false;
    bool showBanner = false;
    bool loadingCache = false;

    uint64_t computeQueued = 0ull;
    uint64_t computeCompleted = 0ull;
    uint64_t computeOutstanding = 0ull;
    uint64_t graphicsQueued = 0ull;
    uint64_t graphicsCompleted = 0ull;
    uint64_t graphicsOutstanding = 0ull;
    uint64_t cachedCount = 0ull;
    uint64_t compiledCount = 0ull;
    uint64_t failedCount = 0ull;
    uint64_t staleCount = 0ull;
    uint64_t elapsedMs = 0ull;
};

struct MenuPrewarmOptions {
    pc_compat::MenuPrewarmMode mode = pc_compat::MenuPrewarmMode::Auto;
    bool isTestProcess = false;
    bool warmLibrary = false;
    bool explicitModeOverride = false;
    uint64_t timeoutMs = 600000ull;      // PC_COMPAT_D3D12_MENU_PREWARM_TIMEOUT_MS (0 = infinite)
    uint64_t settleMs = 2500ull;         // PC_COMPAT_D3D12_MENU_PREWARM_SETTLE_MS
    uint64_t stallTimeoutMs = 30000ull;  // PC_COMPAT_D3D12_MENU_PREWARM_STALL_MS (0 = disabled)
    uint64_t pollIntervalMs = 50ull;
    bool expectComputeFeeder = true;
    bool expectGraphicsFeeder = true;
};

// Resolves startup menu PSO prewarm options from RuntimeConfig + env vars.
// Auto-disables in *_test.exe unit test processes unless explicitly forced on.
[[nodiscard]] MenuPrewarmOptions ResolveMenuPrewarmOptionsFromEnv(bool warmLibrary) noexcept;

// Returns whether Tier-2 all-pack Compute blob prewarming is enabled for a menu prewarm session.
// Configured by PC_COMPAT_D3D12_MENU_PREWARM_ALL_COMPUTE (auto | 1 | 0).
// Auto enables when !warmLibrary (cold .psolib).
[[nodiscard]] bool ShouldSweepAllComputePackEntries(bool warmLibrary) noexcept;

// Coordinates startup/menu PSO prewarming without ever stalling game render or
// PresentX threads. While active, GameInput suppresses title input delivery so
// the title remains on its interactive menu while background workers populate
// the persistent .psolib and GPU driver cache from the standalone .pcshp pack
// and active-pack .gpr recipes.
class MenuPrewarmCoordinator {
public:
    using ProgressReaderFn = std::function<MenuPrewarmRawProgress()>;
    using EndOfHoldFn = std::function<void(MenuPrewarmReleaseReason reason, uint64_t compiledCount)>;

    MenuPrewarmCoordinator();
    ~MenuPrewarmCoordinator();
    MenuPrewarmCoordinator(const MenuPrewarmCoordinator&) = delete;
    MenuPrewarmCoordinator& operator=(const MenuPrewarmCoordinator&) = delete;

    [[nodiscard]] static MenuPrewarmCoordinator& Global() noexcept;

    // Arms menu prewarm for a compiler session. Stops any prior session cleanly.
    // Returns true if menu prewarm is active (Armed/Holding), false if disabled/skipped.
    bool Arm(
        const void* sessionOwner,
        const MenuPrewarmOptions& options,
        std::shared_ptr<AsyncPsoCompiler> compiler,
        ProgressReaderFn progressReader,
        EndOfHoldFn onEndOfHold = {}) noexcept;

    // Marks the active session's compute or graphics feeder as finished.
    void NotifyFeederFinished(const void* sessionOwner, bool isGraphics) noexcept;

    // Called from PresentX on every frame. Lock-free fast path when inactive or non-3D.
    // Entering 3D immediately releases any active hold as an unconditional failsafe.
    void NotifyPresent(bool is3dFrame) noexcept;

    // Triggered by user skip hotkey (Ctrl+Shift+S) or F1 control panel button.
    void RequestUserSkip() noexcept;

    // Cleanly releases and joins the matching monitor thread during teardown.
    // Pass nullptr to disarm unconditionally (e.g. unit test cleanup).
    void Disarm(const void* sessionOwner = nullptr) noexcept;

    // Lock-free hot query for GameInput.dll (exported via BoxPcXsIsMenuPrewarmHoldingInputV1).
    [[nodiscard]] bool IsHoldingInput() const noexcept;

    // Lock-free hot query for PresentX / F1ControlPanel zero-overhead banner gate.
    [[nodiscard]] bool ShouldShowBanner() const noexcept;

    // Returns latest consistent prewarm progress snapshot for HUD & telemetry.
    [[nodiscard]] MenuPrewarmSnapshot Snapshot() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pc_compat::translated_shader_cache
