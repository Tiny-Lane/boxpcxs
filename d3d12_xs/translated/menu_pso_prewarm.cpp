#include "menu_pso_prewarm.h"
#include "translated_pipeline_library.h"
#include "translated_runtime_helpers.h"
#include "../../common/runtime_context.h"
#include "../../debug_trace.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cwchar>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace pc_compat::translated_shader_cache {

namespace {

constexpr uint64_t kPostHoldBannerMinBatch = 10ull;

[[nodiscard]] uint64_t SafeDelta(uint64_t cur, uint64_t base) noexcept
{
    return (cur >= base) ? (cur - base) : 0ull;
}

} // namespace

MenuPrewarmOptions ResolveMenuPrewarmOptionsFromEnv(bool warmLibrary) noexcept
{
    MenuPrewarmOptions opts{};
    opts.warmLibrary = warmLibrary;
    opts.isTestProcess = pc_compat::runtime_context::IsTestProcess();

    try {
        opts.mode = pc_compat::GetRuntimeConfig().menuPrewarmMode;
    } catch (...) {
        opts.mode = pc_compat::MenuPrewarmMode::Auto;
    }

    std::wstring rawEnv;
    if (pc_compat::ReadEnvString(L"PC_COMPAT_D3D12_MENU_PREWARM", rawEnv) && !rawEnv.empty()) {
        std::string ascii;
        ascii.reserve(rawEnv.size());
        for (wchar_t ch : rawEnv) {
            ascii.push_back((ch < 128) ? static_cast<char>(ch) : '?');
        }
        pc_compat::MenuPrewarmMode parsed = opts.mode;
        if (pc_compat::ParseMenuPrewarmMode(ascii, parsed)) {
            opts.mode = parsed;
            opts.explicitModeOverride = true;
        }
    }

    if (opts.isTestProcess && !opts.explicitModeOverride && opts.mode == pc_compat::MenuPrewarmMode::Auto) {
        opts.mode = pc_compat::MenuPrewarmMode::Off;
    }

    opts.timeoutMs = ReadClampedEnvU64(
        L"PC_COMPAT_D3D12_MENU_PREWARM_TIMEOUT_MS", 600000ull, 0ull, 3600000ull);
    opts.settleMs = ReadClampedEnvU64(
        L"PC_COMPAT_D3D12_MENU_PREWARM_SETTLE_MS", 2500ull, 0ull, 30000ull);
    opts.stallTimeoutMs = ReadClampedEnvU64(
        L"PC_COMPAT_D3D12_MENU_PREWARM_STALL_MS", 30000ull, 0ull, 600000ull);
    return opts;
}

bool ShouldSweepAllComputePackEntries(bool warmLibrary) noexcept
{
    std::wstring rawEnv;
    if (pc_compat::ReadEnvString(L"PC_COMPAT_D3D12_MENU_PREWARM_ALL_COMPUTE", rawEnv) && !rawEnv.empty()) {
        if (rawEnv == L"1" || rawEnv == L"true" || rawEnv == L"TRUE" || rawEnv == L"on" || rawEnv == L"ON") {
            return true;
        }
        if (rawEnv == L"0" || rawEnv == L"false" || rawEnv == L"FALSE" || rawEnv == L"off" || rawEnv == L"OFF") {
            return false;
        }
    }
    return !warmLibrary;
}

struct MenuPrewarmCoordinator::Impl {
    // Arm and Disarm hold this across joining the old monitor. The monitor
    // and feeder notifications use only mutex, so they can finish the join.
    std::mutex transitionMutex;
    mutable std::mutex mutex;
    std::condition_variable cv;

    const void* armedOwner = nullptr;
    MenuPrewarmOptions options{};
    std::shared_ptr<AsyncPsoCompiler> compiler;
    ProgressReaderFn progressReader;
    EndOfHoldFn onEndOfHold;
    MenuPrewarmRawProgress baseline{};

    std::atomic<uint8_t> stateAtomic{static_cast<uint8_t>(MenuPrewarmState::Disabled)};
    std::atomic<bool> holdingInput{false};
    std::atomic<bool> showBanner{false};
    std::atomic<bool> first3dObserved{false};
    std::atomic<bool> userSkipRequested{false};
    std::atomic<bool> teardownRequested{false};

    bool computeFeederDone = false;
    bool graphicsFeederDone = false;
    bool boostActive = false;

    uint64_t holdStartMs = 0ull;
    uint64_t settleStartMs = 0ull;
    uint64_t lastProgressMs = 0ull;
    uint64_t lastCompletedCount = 0ull;

    MenuPrewarmSnapshot cachedSnapshot{};
    std::jthread monitorThread;

    void DisarmWhileLocked(const void* sessionOwner) noexcept;

    [[nodiscard]] MenuPrewarmSnapshot BuildSnapshotLocked(
        const MenuPrewarmRawProgress& raw,
        MenuPrewarmState curState,
        MenuPrewarmReleaseReason reason,
        uint64_t nowMs) const noexcept
    {
        MenuPrewarmSnapshot snap{};
        snap.state = curState;
        snap.releaseReason = reason;
        snap.holdingInput = (curState == MenuPrewarmState::Holding || curState == MenuPrewarmState::Settling);

        snap.computeQueued = SafeDelta(raw.computeQueued, baseline.computeQueued);
        const uint64_t csReady = SafeDelta(raw.computeReady, baseline.computeReady);
        const uint64_t csFailed = SafeDelta(raw.computeFailed, baseline.computeFailed);
        const uint64_t csCancelled = SafeDelta(raw.computeCancelled, baseline.computeCancelled);
        snap.computeCompleted = csReady + csFailed + csCancelled;
        snap.computeOutstanding = raw.computeOutstanding;

        snap.graphicsQueued = SafeDelta(raw.graphicsQueued, baseline.graphicsQueued);
        const uint64_t gfxReady = SafeDelta(raw.graphicsReady, baseline.graphicsReady);
        const uint64_t gfxFailed = SafeDelta(raw.graphicsFailed, baseline.graphicsFailed);
        const uint64_t gfxCancelled = SafeDelta(raw.graphicsCancelled, baseline.graphicsCancelled);
        const uint64_t gfxStale = SafeDelta(raw.graphicsStale, baseline.graphicsStale);
        snap.graphicsCompleted = gfxReady + gfxFailed + gfxCancelled + gfxStale;
        snap.graphicsOutstanding = raw.graphicsOutstanding;

        snap.cachedCount = SafeDelta(raw.computeCached, baseline.computeCached) +
            SafeDelta(raw.graphicsCached, baseline.graphicsCached);
        snap.compiledCount = SafeDelta(raw.computeCompiled, baseline.computeCompiled) +
            SafeDelta(raw.graphicsCompiled, baseline.graphicsCompiled);
        snap.failedCount = csFailed + gfxFailed;
        snap.staleCount = gfxStale;

        const uint64_t totalQueued = snap.computeQueued + snap.graphicsQueued;
        const uint64_t totalOutstanding = snap.computeOutstanding + snap.graphicsOutstanding;
        snap.loadingCache = (snap.cachedCount > 0ull) && (snap.cachedCount >= snap.compiledCount);

        if (holdStartMs != 0ull && nowMs >= holdStartMs) {
            snap.elapsedMs = nowMs - holdStartMs;
        }
        snap.showBanner =
            (snap.holdingInput && (totalQueued > 0ull || totalOutstanding > 0ull)) ||
            (!snap.holdingInput && totalOutstanding > 0ull && totalQueued >= kPostHoldBannerMinBatch);
        return snap;
    }

    void RunMonitor(std::stop_token stop) noexcept
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

        std::shared_ptr<AsyncPsoCompiler> localCompiler;
        ProgressReaderFn localReader;
        EndOfHoldFn localEndOfHold;
        MenuPrewarmOptions localOpts{};
        // Feeder completion must precede the progress sample used to drain.
        bool feedersDone = false;
        {
            const std::lock_guard lock(mutex);
            localCompiler = compiler;
            localReader = progressReader;
            localEndOfHold = onEndOfHold;
            localOpts = options;
            feedersDone = computeFeederDone && graphicsFeederDone;
        }

        const uint64_t pollMs = (std::max)(uint64_t{5ull}, localOpts.pollIntervalMs);
        MenuPrewarmReleaseReason finalReason = MenuPrewarmReleaseReason::Drained;
        uint64_t finalCompiled = 0ull;
        bool shouldInvokeEndOfHold = false;

        for (;;) {
            MenuPrewarmRawProgress raw{};
            if (localReader) {
                try {
                    raw = localReader();
                } catch (...) {
                    raw = {};
                }
            }

            const uint64_t nowMs = GetTickCount64();
            bool needActivateBoost = false;
            bool needDeactivateBoost = false;
            bool exitLoop = false;

            {
                std::unique_lock lock(mutex);
                MenuPrewarmState curState =
                    static_cast<MenuPrewarmState>(stateAtomic.load(std::memory_order_acquire));

                const MenuPrewarmSnapshot probe = BuildSnapshotLocked(
                    raw, curState, cachedSnapshot.releaseReason, nowMs);
                const uint64_t totalQueued = probe.computeQueued + probe.graphicsQueued;
                const uint64_t totalCompleted = probe.computeCompleted + probe.graphicsCompleted;
                const uint64_t totalOutstanding = probe.computeOutstanding + probe.graphicsOutstanding;

                auto triggerRelease = [&](MenuPrewarmReleaseReason reason) noexcept {
                    finalReason = reason;
                    finalCompiled = probe.compiledCount;
                    if (boostActive) {
                        boostActive = false;
                        needDeactivateBoost = true;
                    }
                    shouldInvokeEndOfHold =
                        (reason != MenuPrewarmReleaseReason::Teardown) &&
                        (reason != MenuPrewarmReleaseReason::WarmFastSkipped) &&
                        (localEndOfHold != nullptr);
                    curState = MenuPrewarmState::Released;
                    stateAtomic.store(static_cast<uint8_t>(curState), std::memory_order_release);
                    holdingInput.store(false, std::memory_order_release);
                    cachedSnapshot = probe;
                    cachedSnapshot.state = MenuPrewarmState::Released;
                    cachedSnapshot.releaseReason = reason;
                    cachedSnapshot.holdingInput = false;
                    cachedSnapshot.showBanner = false;
                    showBanner.store(false, std::memory_order_release);
                    exitLoop = true;
                };

                if (stop.stop_requested() || teardownRequested.load(std::memory_order_acquire)) {
                    triggerRelease(MenuPrewarmReleaseReason::Teardown);
                } else if (first3dObserved.load(std::memory_order_acquire)) {
                    triggerRelease(MenuPrewarmReleaseReason::Entered3d);
                } else if (userSkipRequested.load(std::memory_order_acquire)) {
                    triggerRelease(MenuPrewarmReleaseReason::UserSkip);
                } else if (curState == MenuPrewarmState::Armed) {
                    if (totalQueued > 0ull || totalOutstanding > 0ull) {
                        curState = MenuPrewarmState::Holding;
                        holdStartMs = nowMs;
                        lastProgressMs = nowMs;
                        lastCompletedCount = totalCompleted;
                        settleStartMs = 0ull;
                        stateAtomic.store(static_cast<uint8_t>(curState), std::memory_order_release);
                        holdingInput.store(true, std::memory_order_release);
                        if (!boostActive) {
                            boostActive = true;
                            needActivateBoost = true;
                        }
                        cachedSnapshot = probe;
                        cachedSnapshot.state = MenuPrewarmState::Holding;
                        cachedSnapshot.releaseReason = MenuPrewarmReleaseReason::None;
                        cachedSnapshot.holdingInput = true;
                        cachedSnapshot.elapsedMs = 0ull;
                        cachedSnapshot.showBanner = true;
                        showBanner.store(cachedSnapshot.showBanner, std::memory_order_release);
                    } else if (feedersDone && totalOutstanding == 0ull) {
                        triggerRelease(localOpts.warmLibrary
                            ? MenuPrewarmReleaseReason::WarmFastSkipped
                            : MenuPrewarmReleaseReason::Drained);
                    } else {
                        cachedSnapshot = probe;
                        showBanner.store(false, std::memory_order_release);
                    }
                } else if (curState == MenuPrewarmState::Holding || curState == MenuPrewarmState::Settling) {
                    const uint64_t elapsedMs = (holdStartMs != 0ull && nowMs >= holdStartMs)
                        ? (nowMs - holdStartMs)
                        : 0ull;

                    if (totalCompleted != lastCompletedCount) {
                        lastCompletedCount = totalCompleted;
                        lastProgressMs = nowMs;
                    }

                    if (localOpts.timeoutMs > 0ull && elapsedMs >= localOpts.timeoutMs) {
                        triggerRelease(MenuPrewarmReleaseReason::Timeout);
                    } else if (feedersDone && totalOutstanding == 0ull) {
                        if (curState == MenuPrewarmState::Holding) {
                            curState = MenuPrewarmState::Settling;
                            settleStartMs = nowMs;
                            stateAtomic.store(static_cast<uint8_t>(curState), std::memory_order_release);
                        }
                        if (localOpts.settleMs == 0ull ||
                            (nowMs >= settleStartMs && (nowMs - settleStartMs) >= localOpts.settleMs)) {
                            triggerRelease(MenuPrewarmReleaseReason::Drained);
                        } else {
                            cachedSnapshot = probe;
                            cachedSnapshot.state = curState;
                            cachedSnapshot.releaseReason = MenuPrewarmReleaseReason::None;
                            showBanner.store(cachedSnapshot.showBanner, std::memory_order_release);
                        }
                    } else {
                        if (curState == MenuPrewarmState::Settling) {
                            curState = MenuPrewarmState::Holding;
                            settleStartMs = 0ull;
                            stateAtomic.store(static_cast<uint8_t>(curState), std::memory_order_release);
                        }
                        if (totalOutstanding > 0ull &&
                            localOpts.stallTimeoutMs > 0ull &&
                            nowMs >= lastProgressMs &&
                            (nowMs - lastProgressMs) >= localOpts.stallTimeoutMs) {
                            triggerRelease(MenuPrewarmReleaseReason::Stalled);
                        } else {
                            cachedSnapshot = probe;
                            cachedSnapshot.state = curState;
                            cachedSnapshot.releaseReason = MenuPrewarmReleaseReason::None;
                            showBanner.store(cachedSnapshot.showBanner, std::memory_order_release);
                        }
                    }
                } else {
                    exitLoop = true;
                }
            }

            if (needActivateBoost && localCompiler) {
                localCompiler->SetMenuPrewarmBoost(true);
            }
            if (needDeactivateBoost && localCompiler) {
                localCompiler->SetMenuPrewarmBoost(false);
            }
            if (exitLoop) {
                break;
            }

            std::unique_lock waitLock(mutex);
            (void)cv.wait_for(
                waitLock,
                std::chrono::milliseconds(pollMs),
                [&]() noexcept {
                    return stop.stop_requested() ||
                        teardownRequested.load(std::memory_order_acquire) ||
                        first3dObserved.load(std::memory_order_acquire) ||
                        userSkipRequested.load(std::memory_order_acquire);
                });
            feedersDone = computeFeederDone && graphicsFeederDone;
        }

        if (shouldInvokeEndOfHold && localEndOfHold) {
            try {
                localEndOfHold(finalReason, finalCompiled);
            } catch (...) {
            }
        }

        const MenuPrewarmSnapshot doneSnap = [&]() noexcept {
            const std::lock_guard lock(mutex);
            return cachedSnapshot;
        }();
        pc_compat::Trace(
            "[pc_compat][menu_prewarm] state=%s reason=%s cs=%llu/%llu gfx=%llu/%llu "
            "cached=%llu compiled=%llu failed=%llu stale=%llu elapsedMs=%llu",
            MenuPrewarmStateName(doneSnap.state),
            MenuPrewarmReleaseReasonName(finalReason),
            static_cast<unsigned long long>(doneSnap.computeCompleted),
            static_cast<unsigned long long>(doneSnap.computeQueued),
            static_cast<unsigned long long>(doneSnap.graphicsCompleted),
            static_cast<unsigned long long>(doneSnap.graphicsQueued),
            static_cast<unsigned long long>(doneSnap.cachedCount),
            static_cast<unsigned long long>(doneSnap.compiledCount),
            static_cast<unsigned long long>(doneSnap.failedCount),
            static_cast<unsigned long long>(doneSnap.staleCount),
            static_cast<unsigned long long>(doneSnap.elapsedMs));
    }
};

MenuPrewarmCoordinator::MenuPrewarmCoordinator()
    : impl_(std::make_unique<Impl>())
{
}

MenuPrewarmCoordinator::~MenuPrewarmCoordinator()
{
    Disarm(nullptr);
}

MenuPrewarmCoordinator& MenuPrewarmCoordinator::Global() noexcept
{
    static MenuPrewarmCoordinator s_global;
    return s_global;
}

bool MenuPrewarmCoordinator::Arm(
    const void* sessionOwner,
    const MenuPrewarmOptions& options,
    std::shared_ptr<AsyncPsoCompiler> compiler,
    ProgressReaderFn progressReader,
    EndOfHoldFn onEndOfHold) noexcept
{
    if (!sessionOwner) {
        return false;
    }
    const std::lock_guard transition(impl_->transitionMutex);
    impl_->DisarmWhileLocked(nullptr);

    MenuPrewarmRawProgress base{};
    if (progressReader) {
        try {
            base = progressReader();
        } catch (...) {
            base = {};
        }
    }

    const std::lock_guard lock(impl_->mutex);
    impl_->armedOwner = sessionOwner;
    impl_->options = options;
    impl_->compiler = std::move(compiler);
    impl_->progressReader = std::move(progressReader);
    impl_->onEndOfHold = std::move(onEndOfHold);
    impl_->baseline = base;
    impl_->computeFeederDone = !options.expectComputeFeeder;
    impl_->graphicsFeederDone = !options.expectGraphicsFeeder;
    impl_->boostActive = false;
    impl_->holdStartMs = 0ull;
    impl_->settleStartMs = 0ull;
    impl_->lastProgressMs = 0ull;
    impl_->lastCompletedCount = 0ull;
    impl_->first3dObserved.store(false, std::memory_order_release);
    impl_->userSkipRequested.store(false, std::memory_order_release);
    impl_->teardownRequested.store(false, std::memory_order_release);
    impl_->holdingInput.store(false, std::memory_order_release);
    impl_->showBanner.store(false, std::memory_order_release);
    impl_->cachedSnapshot = {};

    if (options.mode == pc_compat::MenuPrewarmMode::Off) {
        const MenuPrewarmReleaseReason reason = options.isTestProcess
            ? MenuPrewarmReleaseReason::DisabledTestProcess
            : MenuPrewarmReleaseReason::DisabledByEnv;
        impl_->stateAtomic.store(static_cast<uint8_t>(MenuPrewarmState::Disabled), std::memory_order_release);
        impl_->cachedSnapshot.state = MenuPrewarmState::Disabled;
        impl_->cachedSnapshot.releaseReason = reason;
        return false;
    }

    if (options.mode == pc_compat::MenuPrewarmMode::ColdOnly && options.warmLibrary) {
        impl_->stateAtomic.store(static_cast<uint8_t>(MenuPrewarmState::Released), std::memory_order_release);
        impl_->cachedSnapshot.state = MenuPrewarmState::Released;
        impl_->cachedSnapshot.releaseReason = MenuPrewarmReleaseReason::WarmFastSkipped;
        return false;
    }

    impl_->stateAtomic.store(static_cast<uint8_t>(MenuPrewarmState::Armed), std::memory_order_release);
    impl_->cachedSnapshot.state = MenuPrewarmState::Armed;
    impl_->cachedSnapshot.releaseReason = MenuPrewarmReleaseReason::None;
    try {
        impl_->monitorThread = std::jthread([impl = impl_.get()](std::stop_token stop) {
            impl->RunMonitor(stop);
        });
    } catch (...) {
        impl_->stateAtomic.store(static_cast<uint8_t>(MenuPrewarmState::Disabled), std::memory_order_release);
        impl_->cachedSnapshot.state = MenuPrewarmState::Disabled;
        return false;
    }
    return true;
}

void MenuPrewarmCoordinator::NotifyFeederFinished(const void* sessionOwner, bool isGraphics) noexcept
{
    {
        const std::lock_guard lock(impl_->mutex);
        if (!sessionOwner || impl_->armedOwner != sessionOwner) {
            return;
        }
        if (isGraphics) {
            impl_->graphicsFeederDone = true;
        } else {
            impl_->computeFeederDone = true;
        }
    }
    impl_->cv.notify_all();
}

void MenuPrewarmCoordinator::NotifyPresent(bool is3dFrame) noexcept
{
    if (!is3dFrame) {
        return;
    }
    const auto st = static_cast<MenuPrewarmState>(impl_->stateAtomic.load(std::memory_order_acquire));
    if (st == MenuPrewarmState::Disabled || st == MenuPrewarmState::Released) {
        return;
    }
    if (!impl_->first3dObserved.exchange(true, std::memory_order_acq_rel)) {
        impl_->holdingInput.store(false, std::memory_order_release);
        impl_->showBanner.store(false, std::memory_order_release);
        impl_->cv.notify_all();
    }
}

void MenuPrewarmCoordinator::RequestUserSkip() noexcept
{
    const auto st = static_cast<MenuPrewarmState>(impl_->stateAtomic.load(std::memory_order_acquire));
    if (st == MenuPrewarmState::Disabled || st == MenuPrewarmState::Released) {
        return;
    }
    if (!impl_->userSkipRequested.exchange(true, std::memory_order_acq_rel)) {
        impl_->holdingInput.store(false, std::memory_order_release);
        impl_->showBanner.store(false, std::memory_order_release);
        impl_->cv.notify_all();
    }
}

void MenuPrewarmCoordinator::Impl::DisarmWhileLocked(const void* sessionOwner) noexcept
{
    std::jthread toJoin;
    std::shared_ptr<AsyncPsoCompiler> compilerToUnboost;
    {
        const std::lock_guard lock(mutex);
        if (sessionOwner != nullptr && armedOwner != sessionOwner) {
            return;
        }
        teardownRequested.store(true, std::memory_order_release);
        holdingInput.store(false, std::memory_order_release);
        showBanner.store(false, std::memory_order_release);
        if (boostActive) {
            boostActive = false;
            compilerToUnboost = compiler;
        }
        toJoin = std::move(monitorThread);
        armedOwner = nullptr;
    }
    cv.notify_all();
    if (toJoin.joinable()) {
        toJoin.request_stop();
        toJoin.join();
    }
    if (compilerToUnboost) {
        compilerToUnboost->SetMenuPrewarmBoost(false);
    }
    {
        const std::lock_guard lock(mutex);
        compiler.reset();
        progressReader = nullptr;
        onEndOfHold = nullptr;
    }
}

void MenuPrewarmCoordinator::Disarm(const void* sessionOwner) noexcept
{
    const std::lock_guard transition(impl_->transitionMutex);
    impl_->DisarmWhileLocked(sessionOwner);
}

bool MenuPrewarmCoordinator::IsHoldingInput() const noexcept
{
    return impl_->holdingInput.load(std::memory_order_acquire);
}

bool MenuPrewarmCoordinator::ShouldShowBanner() const noexcept
{
    return impl_->showBanner.load(std::memory_order_acquire);
}

MenuPrewarmSnapshot MenuPrewarmCoordinator::Snapshot() const noexcept
{
    const std::lock_guard lock(impl_->mutex);
    return impl_->cachedSnapshot;
}

} // namespace pc_compat::translated_shader_cache
