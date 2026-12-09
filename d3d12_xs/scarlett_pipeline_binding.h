#pragma once

#include "scarlett_command_stream.h"
#include "scarlett_translated_shader_cache.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat {

inline constexpr uint8_t kScarlettPsoFlagAlphaToCoverage = 1u << 0u;
inline constexpr uint8_t kScarlettPsoFlagRt0BlendEnable  = 1u << 1u;
inline constexpr uint8_t kScarlettPsoFlagCullNone        = 1u << 2u;
inline constexpr uint8_t kScarlettPsoFlagDepthWriteZero  = 1u << 3u;
// Bits 4..5 are reserved for forward blend-mode hints (forward_transparent_renderer.h).
// Bits 6..7 carry title rasterizer culling and winding state.
inline constexpr uint8_t kScarlettPsoFlagCullFront       = 1u << 6u;
inline constexpr uint8_t kScarlettPsoFlagFrontClockwise  = 1u << 7u;

} // namespace pc_compat

namespace pc_compat::scarlett_pipeline {

using PsoLruFrame3dProviderFn = uint64_t (*)(void* context) noexcept;

struct PsoLruFrame3dProvider {
    PsoLruFrame3dProviderFn readFrame3d = nullptr;
    void* context = nullptr;
};

namespace lru_detail {

inline std::atomic<uint64_t>& Frame3dCounter() noexcept
{
    static std::atomic<uint64_t> s_frame3d{0ull};
    return s_frame3d;
}

struct Frame3dProviderState {
    static constexpr size_t kMaxScopedDepth = 32u;
    struct ScopedEntry {
        uint64_t token = 0ull;
        PsoLruFrame3dProvider provider{};
    };

    SRWLOCK lock = SRWLOCK_INIT;
    std::atomic<bool> hasProvider{false};
    PsoLruFrame3dProvider current{};
    PsoLruFrame3dProvider baseProvider{};
    std::array<ScopedEntry, kMaxScopedDepth> stack{};
    size_t stackSize = 0u;
    uint64_t nextToken = 1ull;
};

inline Frame3dProviderState& ProviderState() noexcept
{
    static Frame3dProviderState s_state;
    return s_state;
}

inline std::atomic<uint64_t>& IdleFramesThreshold() noexcept
{
    static std::atomic<uint64_t> s_idleFrames{45ull};
    return s_idleFrames;
}

// A07 phase-1 measurement only: these counters record the existing entry
// points as they are. They do not normalize observation entries and do not
// change idle thresholds, slot touches, or provider priority.
struct PsoLruTelemetryState {
    std::atomic<uint64_t> observeCalls{0ull};
    std::atomic<uint64_t> sampleCalls{0ull};
    std::atomic<uint64_t> sampleViaProviderCalls{0ull};
    std::atomic<uint64_t> observeTicks{0ull};
    std::atomic<uint64_t> sampleTicks{0ull};
    std::atomic<uint64_t> firstDemandCompiles{0ull};
    std::atomic<uint64_t> reloadAfterEvictionCompiles{0ull};
    std::atomic<uint64_t> cacheHitTouches{0ull};
    std::atomic<uint64_t> loadSharedHits{0ull};
    std::atomic<uint64_t> variantHits{0ull};
    // Timing stays off until explicitly enabled so QPC cost is opt-in only.
    std::atomic<bool> timingEnabled{false};
};

inline PsoLruTelemetryState& Telemetry() noexcept
{
    static PsoLruTelemetryState s_state;
    return s_state;
}

inline uint64_t TelemetryNowTicks() noexcept
{
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<uint64_t>(now.QuadPart);
}

} // namespace lru_detail

struct PsoLruTelemetrySnapshot {
    uint64_t observeCalls = 0ull;
    uint64_t sampleCalls = 0ull;
    uint64_t sampleViaProviderCalls = 0ull;
    uint64_t observeTicks = 0ull;
    uint64_t sampleTicks = 0ull;
    uint64_t firstDemandCompiles = 0ull;
    uint64_t reloadAfterEvictionCompiles = 0ull;
    uint64_t cacheHitTouches = 0ull;
    uint64_t loadSharedHits = 0ull;
    uint64_t variantHits = 0ull;
    bool timingEnabled = false;
};

[[nodiscard]] inline PsoLruTelemetrySnapshot SnapshotPsoLruTelemetry() noexcept
{
    auto& telemetry = lru_detail::Telemetry();
    PsoLruTelemetrySnapshot snapshot{};
    snapshot.observeCalls = telemetry.observeCalls.load(std::memory_order_relaxed);
    snapshot.sampleCalls = telemetry.sampleCalls.load(std::memory_order_relaxed);
    snapshot.sampleViaProviderCalls =
        telemetry.sampleViaProviderCalls.load(std::memory_order_relaxed);
    snapshot.observeTicks = telemetry.observeTicks.load(std::memory_order_relaxed);
    snapshot.sampleTicks = telemetry.sampleTicks.load(std::memory_order_relaxed);
    snapshot.firstDemandCompiles =
        telemetry.firstDemandCompiles.load(std::memory_order_relaxed);
    snapshot.reloadAfterEvictionCompiles =
        telemetry.reloadAfterEvictionCompiles.load(std::memory_order_relaxed);
    snapshot.cacheHitTouches = telemetry.cacheHitTouches.load(std::memory_order_relaxed);
    snapshot.loadSharedHits = telemetry.loadSharedHits.load(std::memory_order_relaxed);
    snapshot.variantHits = telemetry.variantHits.load(std::memory_order_relaxed);
    snapshot.timingEnabled = telemetry.timingEnabled.load(std::memory_order_relaxed);
    return snapshot;
}

inline void SetPsoLruTelemetryTimingEnabled(bool enabled) noexcept
{
    lru_detail::Telemetry().timingEnabled.store(enabled, std::memory_order_relaxed);
}

inline void ObservePsoLruFrame3d(uint64_t scene3dFrame) noexcept
{
    auto& telemetry = lru_detail::Telemetry();
    telemetry.observeCalls.fetch_add(1ull, std::memory_order_relaxed);
    const bool timed = telemetry.timingEnabled.load(std::memory_order_relaxed);
    const uint64_t started = timed ? lru_detail::TelemetryNowTicks() : 0ull;
    uint64_t cur = lru_detail::Frame3dCounter().load(std::memory_order_relaxed);
    while (scene3dFrame > cur &&
           !lru_detail::Frame3dCounter().compare_exchange_weak(
               cur, scene3dFrame, std::memory_order_relaxed)) {
    }
    if (timed) {
        const uint64_t ended = lru_detail::TelemetryNowTicks();
        if (ended >= started) {
            telemetry.observeTicks.fetch_add(ended - started, std::memory_order_relaxed);
        }
    }
}

// Installs an optional scene-frame clock provider by value (readFrame3d == nullptr
// restores the default monotonic counter driven by ObservePsoLruFrame3d).
// Acquires the exclusive provider SRWLOCK to drain all concurrent
// CurrentPsoLruFrame3d() readers before returning. Provider callbacks must be
// non-reentrant leaf reads (must not invoke SetPsoLruFrame3dProvider).
inline PsoLruFrame3dProvider SetPsoLruFrame3dProvider(
    PsoLruFrame3dProvider provider) noexcept
{
    auto& state = lru_detail::ProviderState();
    AcquireSRWLockExclusive(&state.lock);
    const PsoLruFrame3dProvider previous = state.current;
    state.current = provider;
    if (state.stackSize == 0u) {
        state.baseProvider = provider;
    }
    state.hasProvider.store(provider.readFrame3d != nullptr, std::memory_order_release);
    ReleaseSRWLockExclusive(&state.lock);
    return previous;
}

[[nodiscard]] inline uint64_t CurrentPsoLruFrame3d() noexcept
{
    auto& telemetry = lru_detail::Telemetry();
    telemetry.sampleCalls.fetch_add(1ull, std::memory_order_relaxed);
    const bool timed = telemetry.timingEnabled.load(std::memory_order_relaxed);
    const uint64_t started = timed ? lru_detail::TelemetryNowTicks() : 0ull;
    auto& state = lru_detail::ProviderState();
    uint64_t value = 0ull;
    if (!state.hasProvider.load(std::memory_order_acquire)) {
        value = lru_detail::Frame3dCounter().load(std::memory_order_relaxed);
    } else {
        AcquireSRWLockShared(&state.lock);
        const PsoLruFrame3dProvider active = state.current;
        if (active.readFrame3d) {
            telemetry.sampleViaProviderCalls.fetch_add(1ull, std::memory_order_relaxed);
            value = active.readFrame3d(active.context);
        } else {
            value = lru_detail::Frame3dCounter().load(std::memory_order_relaxed);
        }
        ReleaseSRWLockShared(&state.lock);
    }
    if (timed) {
        const uint64_t ended = lru_detail::TelemetryNowTicks();
        if (ended >= started) {
            telemetry.sampleTicks.fetch_add(ended - started, std::memory_order_relaxed);
        }
    }
    return value;
}

// RAII guard installing an injectable scene-frame clock provider by value.
// Destroying the guard drains all concurrent CurrentPsoLruFrame3d() readers
// under the exclusive SRWLOCK before returning and removes only its own token
// so overlapping or out-of-order scopes never restore a destroyed provider.
class ScopedPsoLruFrame3dProvider {
public:
    explicit ScopedPsoLruFrame3dProvider(PsoLruFrame3dProvider provider) noexcept
    {
        auto& state = lru_detail::ProviderState();
        AcquireSRWLockExclusive(&state.lock);
        if (state.stackSize < lru_detail::Frame3dProviderState::kMaxScopedDepth) {
            token_ = state.nextToken++;
            if (token_ == 0ull) {
                token_ = state.nextToken++;
            }
            state.stack[state.stackSize++] = {token_, provider};
            state.current = provider;
            state.hasProvider.store(provider.readFrame3d != nullptr, std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&state.lock);
    }

    ScopedPsoLruFrame3dProvider(const ScopedPsoLruFrame3dProvider&) = delete;
    ScopedPsoLruFrame3dProvider& operator=(const ScopedPsoLruFrame3dProvider&) = delete;

    ~ScopedPsoLruFrame3dProvider() noexcept
    {
        if (token_ == 0ull) {
            return;
        }
        auto& state = lru_detail::ProviderState();
        AcquireSRWLockExclusive(&state.lock);
        size_t found = state.stackSize;
        for (size_t i = state.stackSize; i > 0u; --i) {
            if (state.stack[i - 1u].token == token_) {
                found = i - 1u;
                break;
            }
        }
        if (found < state.stackSize) {
            const bool wasTop = (found + 1u == state.stackSize);
            for (size_t i = found + 1u; i < state.stackSize; ++i) {
                state.stack[i - 1u] = state.stack[i];
            }
            --state.stackSize;
            state.stack[state.stackSize] = {};
            if (wasTop) {
                state.current = (state.stackSize > 0u)
                    ? state.stack[state.stackSize - 1u].provider
                    : state.baseProvider;
                state.hasProvider.store(
                    state.current.readFrame3d != nullptr, std::memory_order_release);
            }
        }
        ReleaseSRWLockExclusive(&state.lock);
    }

private:
    uint64_t token_ = 0ull;
};

inline void SetPsoLruIdleThresholdFrames(uint64_t frames) noexcept
{
    lru_detail::IdleFramesThreshold().store(frames, std::memory_order_relaxed);
}

[[nodiscard]] inline uint64_t CurrentPsoLruIdleThresholdFrames() noexcept
{
    return lru_detail::IdleFramesThreshold().load(std::memory_order_relaxed);
}

// These entry points take native COM objects resolved by the caller from
// trusted creation outputs. Keep each bound object alive through execution.
// PSO and root-signature binding remain separate commands so the caller can
// preserve the title's ordering and root-argument invalidation rules.
namespace detail {

inline HRESULT ValidateGraphicsBinding(ID3D12GraphicsCommandList* list, ID3D12DeviceChild* object)
{
    if (!list || !object || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return E_INVALIDARG;
    }
    Microsoft::WRL::ComPtr<IUnknown> listDevice;
    HRESULT hr = list->GetDevice(IID_PPV_ARGS(listDevice.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }
    Microsoft::WRL::ComPtr<IUnknown> objectDevice;
    hr = object->GetDevice(IID_PPV_ARGS(objectDevice.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }
    return listDevice.Get() == objectDevice.Get() ? S_OK : E_INVALIDARG;
}

inline HRESULT ValidateVtableRecording(const ScarlettCommandStream& stream) noexcept
{
    std::span<const std::uint32_t> packets;
    return !stream.Prefix().fastLimit && stream.Recorded(packets) && packets.empty()
        ? S_OK : DXGI_ERROR_INVALID_CALL;
}

} // namespace detail

// Slow-path binding for a native Desktop graphics PSO.
// Apply this operation once when a translated graphics PSO identity is
// known. Give the shim its native graphics PSO, with the static state baked
// in during creation. The title's console packet stays in its stream adapter.
inline HRESULT BindGraphicsPipeline(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pipeline)
{
    const HRESULT hr = detail::ValidateGraphicsBinding(list, pipeline);
    if (SUCCEEDED(hr)) {
        list->SetPipelineState(pipeline);
    }
    return hr;
}

// Slow-path binding for a native Desktop graphics root signature.
inline HRESULT BindGraphicsRootSignature(ID3D12GraphicsCommandList* list, ID3D12RootSignature* root)
{
    const HRESULT hr = detail::ValidateGraphicsBinding(list, root);
    if (SUCCEEDED(hr)) {
        list->SetGraphicsRootSignature(root);
    }
    return hr;
}

struct GraphicsTargetSignature {
    UINT numRtvs = 0u;
    DXGI_FORMAT rtvFormats[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
    UINT sampleCount = 1u;
    std::optional<UINT> sampleMaskOverride;

    void Normalize() noexcept
    {
        numRtvs = (std::min)(numRtvs, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
        for (UINT i = numRtvs; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            rtvFormats[i] = DXGI_FORMAT_UNKNOWN;
        }
        if (sampleCount == 0u) {
            sampleCount = 1u;
        }
    }

    [[nodiscard]] bool operator==(const GraphicsTargetSignature& other) const noexcept
    {
        if (numRtvs != other.numRtvs || dsvFormat != other.dsvFormat ||
            sampleCount != other.sampleCount || sampleMaskOverride != other.sampleMaskOverride) {
            return false;
        }
        const UINT count = (std::min)(
            numRtvs, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
        for (UINT i = 0u; i < count; ++i) {
            if (rtvFormats[i] != other.rtvFormats[i]) {
                return false;
            }
        }
        return true;
    }
};

struct GraphicsTargetSignatureHash {
    size_t operator()(const GraphicsTargetSignature& sig) const noexcept
    {
        uint64_t h = 14695981039346656037ull;
        const UINT count = (std::min)(
            sig.numRtvs, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
        const auto mix = [&h](uint64_t v) noexcept {
            h ^= v;
            h *= 1099511628211ull;
        };
        mix(count);
        for (UINT i = 0u; i < count; ++i) {
            mix(static_cast<uint64_t>(sig.rtvFormats[i]));
        }
        mix(static_cast<uint64_t>(sig.dsvFormat));
        mix(sig.sampleCount ? sig.sampleCount : 1u);
        mix(sig.sampleMaskOverride ? (UINT64{1} << 32u) | *sig.sampleMaskOverride : 0ull);
        return static_cast<size_t>(h);
    }
};

// One per device bridge. The title identity is an opaque key. The creation
// path owns its ABI, including the readable PSO bytes at +0x10..+0x2F.
// Register only after that object and the native PSO have both been created.
// The root identity is the value supplied in the same title stream.
class GraphicsPipelineRegistry {
public:
    using GraphicsTargetSignature = pc_compat::scarlett_pipeline::GraphicsTargetSignature;
    using GraphicsTargetSignatureHash = pc_compat::scarlett_pipeline::GraphicsTargetSignatureHash;

    struct TranslatedOverlay {
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedGraphicsPlan> plan;
        bool isRectListVariant = false;
        uint64_t rectListGsSignatureHash = 0ull;
    };

    static DXGI_FORMAT AlternateRtvColorSpace(DXGI_FORMAT format) noexcept
    {
        switch (format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_UNORM: return DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
        default: return DXGI_FORMAT_UNKNOWN;
        }
    }

    // Shared overlay publication slot owned by a title PSO registration and
    // shared across all copies of its Binding. Allows command lists that bound
    // the title PSO before async compilation finished to observe the attached
    // overlay immediately without races or premature release.
    struct TranslatedOverlaySlot {
        using ColorSpaceFactory = std::function<std::shared_ptr<const TranslatedOverlay>(
            const TranslatedOverlay&, DXGI_FORMAT)>;
        using TargetVariantFactory = std::function<std::shared_ptr<const TranslatedOverlay>(
            const TranslatedOverlay&, const GraphicsTargetSignature&)>;
        using RectListVariantFactory = std::function<std::shared_ptr<const TranslatedOverlay>(
            const TranslatedOverlay&, const GraphicsTargetSignature*)>;

        std::atomic<const TranslatedOverlay*> current{nullptr};
        mutable std::mutex mutex;
        mutable std::condition_variable publishCv;
        std::shared_ptr<const TranslatedOverlay> latest;
        std::vector<std::shared_ptr<const TranslatedOverlay>> retired;

        // A single status-returning request owns each compile attempt. The
        // attempt token prevents a completion and its submit return from
        // accounting for the same failure twice (or resetting a later retry).
        bool SetLazyCompile(std::function<HRESULT(uint64_t)> callback)
        {
            const std::lock_guard lock(mutex);
            if (!callback || LoadRaw() || lazyCompileReady.load(std::memory_order_relaxed)) {
                return false;
            }
            lazyCompileCallback = std::move(callback);
            lazyCompileRetries = 0u;
            lazyCompileHr.store(S_FALSE, std::memory_order_relaxed);
            lazyCompileScheduled.store(false, std::memory_order_relaxed);
            lazyCompileReady.store(true, std::memory_order_release);
            return true;
        }

        void FinishLazyCompileFailure(uint64_t attempt, HRESULT hr, bool terminal = false) noexcept
        {
            {
                const std::lock_guard lock(mutex);
                if (LoadRaw() || attempt != lazyCompileAttempt ||
                    !lazyCompileScheduled.load(std::memory_order_relaxed)) {
                    return;
                }
                lazyCompileHr.store(FAILED(hr) ? hr : E_FAIL, std::memory_order_release);
                if (terminal || !lazyCompileCallback || lazyCompileRetries >= kMaxLazyCompileRetries) {
                    lazyCompileCallback = nullptr;
                    lazyCompileReady.store(false, std::memory_order_release);
                } else {
                    ++lazyCompileRetries;
                }
                pendingPromotion = {};
                lazyCompileScheduled.store(false, std::memory_order_release);
            }
            publishCv.notify_all();
        }

        // The materializer binds its exact compiler key before submitting.
        // An indirect/screen demand can arrive during preparation or while
        // the job is queued; remember urgency even before the key exists.
        bool BindPendingPromotion(uint64_t attempt, std::function<void()> promote)
        {
            const std::lock_guard lock(mutex);
            if (attempt != lazyCompileAttempt ||
                !lazyCompileScheduled.load(std::memory_order_relaxed) || LoadRaw()) return false;
            pendingPromotion = std::move(promote);
            return urgentDemand.load(std::memory_order_acquire);
        }

        void PromotePendingCompile() noexcept
        {
            if (LoadRaw() || !HasPendingCompilation()) return;
            urgentDemand.store(true, std::memory_order_release);
            try {
                std::function<void()> promote;
                {
                    const std::lock_guard lock(mutex);
                    promote = pendingPromotion;
                }
                // Do not acquire the compiler mutex under the slot mutex:
                // its completion callback may publish to this very slot.
                if (promote) promote();
            } catch (...) {
                // Priority is advisory, not a compile-result signal.
            }
        }

        bool TriggerLazyCompile() noexcept
        {
            if (LoadRaw() || !lazyCompileReady.load(std::memory_order_acquire) ||
                lazyCompileScheduled.load(std::memory_order_acquire)) {
                return false;
            }
            uint64_t attempt = 0u;
            bool reloadAfterEviction = false;
            try {
                std::function<HRESULT(uint64_t)> callback;
                {
                    const std::lock_guard lock(mutex);
                    if (LoadRaw() || !lazyCompileReady.load(std::memory_order_relaxed) ||
                        lazyCompileScheduled.load(std::memory_order_relaxed) || !lazyCompileCallback) {
                        return false;
                    }
                    attempt = ++lazyCompileAttempt;
                    lazyCompileScheduled.store(true, std::memory_order_release);
                    reloadAfterEviction = evictCount.load(std::memory_order_relaxed) > 0u;
                    callback = lazyCompileCallback;
                }
                // First demand has evictCount == 0; later scheduled attempts
                // after an idle eviction are reloads. Classification only.
                auto& telemetry = lru_detail::Telemetry();
                (reloadAfterEviction ? telemetry.reloadAfterEvictionCompiles
                                     : telemetry.firstDemandCompiles)
                    .fetch_add(1ull, std::memory_order_relaxed);
                const HRESULT hr = callback(attempt);
                if (FAILED(hr)) {
                    FinishLazyCompileFailure(attempt, hr);
                    return false;
                }
                return true;
            } catch (...) {
                if (attempt != 0u) {
                    FinishLazyCompileFailure(attempt, E_FAIL);
                }
                return false;
            }
        }

        void Publish(std::shared_ptr<const TranslatedOverlay> overlay, uint64_t attempt = 0u)
        {
            {
                const std::lock_guard lock(mutex);
                if (attempt != 0u && (attempt != lazyCompileAttempt ||
                    !lazyCompileScheduled.load(std::memory_order_relaxed))) {
                    return;
                }
                for (auto& kv : targetVariants) {
                    if (kv.second.overlay) {
                        retired.push_back(std::move(kv.second.overlay));
                    }
                }
                targetVariants.clear();
                if (rectListBaseVariant) {
                    retired.push_back(rectListBaseVariant);
                    rectListBaseVariant.reset();
                }
                rectListBaseAttempted = false;
                for (auto& kv : rectListTargetVariants) {
                    if (kv.second.overlay) {
                        retired.push_back(std::move(kv.second.overlay));
                    }
                }
                rectListTargetVariants.clear();
                // Keep lazyCompileCallback armed for re-materialization if this
                // slot is later evicted under cold PSO LRU pressure (only holds
                // weakSlot + spec, zero reference cycles).
                pendingPromotion = {};
                lazyCompileHr.store(S_OK, std::memory_order_release);
                lazyCompileScheduled.store(false, std::memory_order_release);
                lazyCompileReady.store(false, std::memory_order_release);
                if (latest) {
                    retired.push_back(latest);
                }
                latest = std::move(overlay);
                lastUsedMs.store(::GetTickCount64(), std::memory_order_relaxed);
                lastUsedFrame3d.store(CurrentPsoLruFrame3d(), std::memory_order_relaxed);
                current.store(latest.get(), std::memory_order_release);
            }
            publishCv.notify_all();
        }

        void PublishLazyOverlay(uint64_t attempt, TranslatedOverlay overlay) noexcept
        {
            try {
                Publish(std::make_shared<TranslatedOverlay>(std::move(overlay)), attempt);
            } catch (const std::bad_alloc&) {
                FinishLazyCompileFailure(attempt, E_OUTOFMEMORY);
            } catch (...) {
                FinishLazyCompileFailure(attempt, E_FAIL);
            }
        }

        [[nodiscard]] const TranslatedOverlay* WaitForPendingOverlay(uint32_t maxWaitMs) const noexcept
        {
            if (const auto* ready = LoadRaw()) {
                return ready;
            }
            if (maxWaitMs == 0u || !HasPendingCompilation()) {
                return LoadRaw();
            }
            std::unique_lock lock(mutex);
            (void)publishCv.wait_for(lock, std::chrono::milliseconds(maxWaitMs), [&]() noexcept {
                return LoadRaw() != nullptr || !lazyCompileReady.load(std::memory_order_acquire) ||
                    !lazyCompileScheduled.load(std::memory_order_acquire);
            });
            return LoadRaw();
        }

        [[nodiscard]] bool HasPendingCompilation() const noexcept
        {
            return lazyCompileReady.load(std::memory_order_acquire) && !LoadRaw();
        }

        // Foreground demand is a correctness dependency, not speculative
        // prewarm. Use one wall-clock deadline and do not consume the shared
        // frame budget (which may already have been exhausted by other PSOs).
        [[nodiscard]] HRESULT ResolveDemandedOverlay(uint32_t timeoutMs, uint32_t pollMs) noexcept
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
            do {
                if (const HRESULT hr = DemandStatus(); hr != E_PENDING) return hr;
                PromotePendingCompile();
                (void)TriggerLazyCompile();
                if (const HRESULT hr = DemandStatus(); hr != E_PENDING) return hr;
                const auto left = std::chrono::ceil<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now()).count();
                if (left <= 0) break;
                (void)WaitForPendingOverlay(static_cast<uint32_t>(
                    (std::min)(left, static_cast<decltype(left)>((std::max)(1u, pollMs)))));
            } while (std::chrono::steady_clock::now() < deadline);
            const HRESULT hr = DemandStatus();
            return hr == E_PENDING ? HRESULT_FROM_WIN32(ERROR_TIMEOUT) : hr;
        }

        [[nodiscard]] HRESULT LastLazyCompileHr() const noexcept
        {
            return lazyCompileHr.load(std::memory_order_acquire);
        }

        // Read the outcome consistently with publication and retry transitions.
        [[nodiscard]] HRESULT DemandStatus() const noexcept
        {
            const std::lock_guard lock(mutex);
            if (LoadRaw()) return S_OK;
            if (lazyCompileReady.load(std::memory_order_relaxed)) return E_PENDING;
            const HRESULT hr = lazyCompileHr.load(std::memory_order_relaxed);
            return FAILED(hr) ? hr : E_FAIL;
        }

        void SetScreenPassPriority(bool priority) noexcept
        {
            screenPassPriority.store(priority, std::memory_order_release);
        }

        [[nodiscard]] bool IsScreenPassPriority() const noexcept
        {
            return screenPassPriority.load(std::memory_order_acquire);
        }

        // Opaque presence/identity check only; never dereference the returned
        // pointer across concurrent eviction. Use LoadShared() when accessing
        // overlay fields.
        [[nodiscard]] const TranslatedOverlay* LoadRaw() const noexcept
        {
            return current.load(std::memory_order_acquire);
        }

        [[nodiscard]] bool HasOverlay() const noexcept
        {
            return current.load(std::memory_order_acquire) != nullptr;
        }

        void Touch(uint64_t nowMs, uint64_t frame3d = UINT64_MAX) noexcept
        {
            // Production Touch() is the desktopGfxCache hit path only.
            lru_detail::Telemetry().cacheHitTouches.fetch_add(1ull, std::memory_order_relaxed);
            if (nowMs != 0ull) {
                lastUsedMs.store(nowMs, std::memory_order_relaxed);
            }
            const uint64_t f3d = (frame3d == UINT64_MAX) ? CurrentPsoLruFrame3d() : frame3d;
            lastUsedFrame3d.store(f3d, std::memory_order_relaxed);
        }

        [[nodiscard]] uint64_t LastUsedMs() const noexcept
        {
            return lastUsedMs.load(std::memory_order_relaxed);
        }

        [[nodiscard]] uint64_t LastUsedFrame3d() const noexcept
        {
            return lastUsedFrame3d.load(std::memory_order_relaxed);
        }

        [[nodiscard]] uint32_t EvictCount() const noexcept
        {
            return evictCount.load(std::memory_order_relaxed);
        }

        [[nodiscard]] std::shared_ptr<const TranslatedOverlay> LoadShared(
            uint64_t nowMs = 0ull,
            uint64_t frame3d = UINT64_MAX) noexcept
        {
            if (current.load(std::memory_order_acquire) == nullptr) {
                return {};
            }
            const std::lock_guard lock(mutex);
            if (!latest) {
                return {};
            }
            if (nowMs != 0ull) {
                lastUsedMs.store(nowMs, std::memory_order_relaxed);
                const uint64_t f3d = (frame3d == UINT64_MAX) ? CurrentPsoLruFrame3d() : frame3d;
                lastUsedFrame3d.store(f3d, std::memory_order_relaxed);
            }
            lru_detail::Telemetry().loadSharedHits.fetch_add(1ull, std::memory_order_relaxed);
            return latest;
        }

        // Evicts the resident base overlay and all target/rectlist variants when
        // this slot has been idle past both idleThresholdFrames (3D frames) and
        // idleThresholdMs (wall clock), scaled by per-slot reload backoff
        // (1x / 2x / 4x), can re-materialize via lazyCompileCallback, and no
        // recording command list or active caller holds a shared_ptr to any
        // overlay in the slot (use_count == 1). Dropped shared_ptrs are appended
        // to outDropped so caller releases COM pipeline references outside
        // slot->mutex.
        bool TryEvictIfIdle(
            uint64_t nowMs,
            uint64_t idleThresholdMs,
            uint64_t curFrame3d,
            uint64_t idleThresholdFrames,
            std::vector<std::shared_ptr<const TranslatedOverlay>>& outDropped,
            size_t& outEvictedPipelines) noexcept
        try
        {
            const std::lock_guard lock(mutex);
            if (!latest || !lazyCompileCallback ||
                lazyCompileScheduled.load(std::memory_order_relaxed)) {
                return false;
            }
            const uint32_t priorEvicts = evictCount.load(std::memory_order_relaxed);
            const uint64_t backoffShift = (priorEvicts >= 2u) ? 2ull : static_cast<uint64_t>(priorEvicts);
            const uint64_t effectiveIdleFrames = idleThresholdFrames << backoffShift;
            const uint64_t effectiveIdleMs = idleThresholdMs << backoffShift;
            if (effectiveIdleFrames > 0ull) {
                if (curFrame3d == 0ull) {
                    return false;
                }
                const uint64_t usedFrame = lastUsedFrame3d.load(std::memory_order_relaxed);
                if (curFrame3d < usedFrame || (curFrame3d - usedFrame) < effectiveIdleFrames) {
                    return false;
                }
            }
            if (effectiveIdleMs > 0ull) {
                const uint64_t used = lastUsedMs.load(std::memory_order_relaxed);
                if (used == 0ull || nowMs < used || (nowMs - used) < effectiveIdleMs) {
                    return false;
                }
            }
            auto isExclusive = [](const std::shared_ptr<const TranslatedOverlay>& ov) noexcept {
                return !ov || ov.use_count() <= 1;
            };
            if (!isExclusive(latest) || !isExclusive(rectListBaseVariant)) {
                return false;
            }
            for (const auto& kv : targetVariants) {
                if (!isExclusive(kv.second.overlay)) {
                    return false;
                }
            }
            for (const auto& kv : rectListTargetVariants) {
                if (!isExclusive(kv.second.overlay)) {
                    return false;
                }
            }
            for (const auto& prev : retired) {
                if (!isExclusive(prev)) {
                    return false;
                }
            }

            auto collect = [&](std::shared_ptr<const TranslatedOverlay>& ov) {
                if (!ov) {
                    return;
                }
                if (ov->pipeline) {
                    ++outEvictedPipelines;
                }
                outDropped.push_back(std::move(ov));
            };
            collect(latest);
            for (auto& kv : targetVariants) {
                collect(kv.second.overlay);
            }
            targetVariants.clear();
            collect(rectListBaseVariant);
            rectListBaseAttempted = false;
            for (auto& kv : rectListTargetVariants) {
                collect(kv.second.overlay);
            }
            rectListTargetVariants.clear();
            for (auto& prev : retired) {
                collect(prev);
            }
            retired.clear();

            current.store(nullptr, std::memory_order_release);
            urgentDemand.store(false, std::memory_order_release);
            pendingPromotion = {};
            lazyCompileRetries = 0u;
            lazyCompileHr.store(S_FALSE, std::memory_order_release);
            lazyCompileReady.store(true, std::memory_order_release);
            evictCount.fetch_add(1u, std::memory_order_relaxed);
            return true;
        }
        catch (...) {
            return false;
        }

        void SetColorSpaceFactory(ColorSpaceFactory factory)
        {
            const std::lock_guard lock(mutex);
            colorSpaceFactory = std::move(factory);
        }

        void SetTargetVariantFactory(TargetVariantFactory factory)
        {
            const std::lock_guard lock(mutex);
            targetVariantFactory = std::move(factory);
        }

        void SetRectListVariantFactory(RectListVariantFactory factory)
        {
            const std::lock_guard lock(mutex);
            rectListVariantFactory = std::move(factory);
        }

        [[nodiscard]] std::shared_ptr<const TranslatedOverlay> ResolveTargetVariant(
            const std::shared_ptr<const TranslatedOverlay>& base,
            const GraphicsTargetSignature& requested,
            uint64_t nowMs = 0ull,
            uint64_t frame3d = UINT64_MAX) noexcept
        try {
            GraphicsTargetSignature sig = requested;
            sig.Normalize();
            TargetVariantFactory factoryCopy;
            ColorSpaceFactory csFallback;
            std::shared_ptr<const TranslatedOverlay> baseKeep;
            {
                const std::lock_guard lock(mutex);
                if (!base || latest.get() != base.get() || !base->plan) {
                    return {};
                }
                if (nowMs != 0ull) {
                    lastUsedMs.store(nowMs, std::memory_order_relaxed);
                    const uint64_t f3d = (frame3d == UINT64_MAX) ? CurrentPsoLruFrame3d() : frame3d;
                    lastUsedFrame3d.store(f3d, std::memory_order_relaxed);
                }
                const UINT baseSamples = base->plan->sampleCount ? base->plan->sampleCount : 1u;
                if (!sig.sampleMaskOverride && sig.sampleCount == baseSamples &&
                    sig.numRtvs == base->plan->numRenderTargets &&
                    sig.dsvFormat == base->plan->dsvFormat) {
                    bool sameFormats = true;
                    for (UINT i = 0u; i < sig.numRtvs; ++i) {
                        if (sig.rtvFormats[i] != base->plan->rtvFormats[i]) {
                            sameFormats = false;
                            break;
                        }
                    }
                    if (sameFormats) {
                        // Existing overlay returned without invoking a factory.
                        lru_detail::Telemetry().variantHits.fetch_add(
                            1ull, std::memory_order_relaxed);
                        return base;
                    }
                }
                const auto it = targetVariants.find(sig);
                if (it != targetVariants.end()) {
                    if (it->second.overlay) {
                        lru_detail::Telemetry().variantHits.fetch_add(
                            1ull, std::memory_order_relaxed);
                    }
                    return it->second.overlay;
                }
                if (targetVariants.size() >= kMaxTargetVariantsPerSlot) {
                    return {};
                }
                if (targetVariantFactory) {
                    factoryCopy = targetVariantFactory;
                    baseKeep = latest;
                } else if (!sig.sampleMaskOverride && colorSpaceFactory &&
                           sig.numRtvs == 1u && sig.sampleCount == baseSamples &&
                           base->plan->numRenderTargets == 1u &&
                           sig.dsvFormat == base->plan->dsvFormat &&
                           sig.rtvFormats[0] == AlternateRtvColorSpace(base->plan->rtvFormats[0])) {
                    csFallback = colorSpaceFactory;
                    baseKeep = latest;
                } else {
                    return {};
                }
            }
            auto built = factoryCopy
                ? factoryCopy(*baseKeep, sig)
                : csFallback(*baseKeep, sig.rtvFormats[0]);
            const std::lock_guard lock(mutex);
            if (latest.get() != baseKeep.get()) {
                if (built) {
                    retired.push_back(std::move(built));
                }
                return {};
            }
            if (nowMs != 0ull) {
                lastUsedMs.store(nowMs, std::memory_order_relaxed);
                const uint64_t f3d = (frame3d == UINT64_MAX) ? CurrentPsoLruFrame3d() : frame3d;
                lastUsedFrame3d.store(f3d, std::memory_order_relaxed);
            }
            const auto [it, inserted] = targetVariants.try_emplace(sig);
            if (inserted) {
                it->second.overlay = std::move(built);
                it->second.attempted = true;
            } else {
                it->second.attempted = true;
                if (it->second.overlay) {
                    if (built) {
                        retired.push_back(std::move(built));
                    }
                } else if (built) {
                    it->second.overlay = std::move(built);
                }
            }
            return it->second.overlay;
        } catch (...) {
            return {};
        }

        [[nodiscard]] std::shared_ptr<const TranslatedOverlay> ResolveRectListVariant(
            const std::shared_ptr<const TranslatedOverlay>& base,
            const GraphicsTargetSignature* requested = nullptr,
            uint64_t nowMs = 0ull,
            uint64_t frame3d = UINT64_MAX) noexcept
        try {
            const auto planMatchesSig = [](
                const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan,
                const GraphicsTargetSignature& sig) noexcept -> bool {
                const UINT planSamples = plan.sampleCount ? plan.sampleCount : 1u;
                if (sig.sampleMaskOverride || sig.sampleCount != planSamples ||
                    sig.numRtvs != plan.numRenderTargets ||
                    sig.dsvFormat != plan.dsvFormat) {
                    return false;
                }
                for (UINT i = 0u; i < sig.numRtvs; ++i) {
                    if (sig.rtvFormats[i] != plan.rtvFormats[i]) {
                        return false;
                    }
                }
                return true;
            };

            GraphicsTargetSignature normalizedSig{};
            const bool hasRequestedSig = (requested != nullptr);
            if (hasRequestedSig) {
                normalizedSig = *requested;
                normalizedSig.Normalize();
            }
            if (base && base->plan && base->isRectListVariant) {
                if (!hasRequestedSig || planMatchesSig(*base->plan, normalizedSig)) {
                    if (nowMs != 0ull) {
                        lastUsedMs.store(nowMs, std::memory_order_relaxed);
                        const uint64_t f3d = (frame3d == UINT64_MAX) ? CurrentPsoLruFrame3d() : frame3d;
                        lastUsedFrame3d.store(f3d, std::memory_order_relaxed);
                    }
                    lru_detail::Telemetry().variantHits.fetch_add(
                        1ull, std::memory_order_relaxed);
                    return base;
                }
            }

            RectListVariantFactory factoryCopy;
            std::shared_ptr<const TranslatedOverlay> baseKeep;
            {
                const std::lock_guard lock(mutex);
                if (!base || !latest || latest.get() != base.get() || !latest->plan) {
                    return {};
                }
                if (nowMs != 0ull) {
                    lastUsedMs.store(nowMs, std::memory_order_relaxed);
                    const uint64_t f3d = (frame3d == UINT64_MAX) ? CurrentPsoLruFrame3d() : frame3d;
                    lastUsedFrame3d.store(f3d, std::memory_order_relaxed);
                }
                if (latest->isRectListVariant) {
                    if (!hasRequestedSig || planMatchesSig(*latest->plan, normalizedSig)) {
                        lru_detail::Telemetry().variantHits.fetch_add(
                            1ull, std::memory_order_relaxed);
                        return latest;
                    }
                }
                if (!hasRequestedSig) {
                    if (rectListBaseAttempted) {
                        if (rectListBaseVariant) {
                            lru_detail::Telemetry().variantHits.fetch_add(
                                1ull, std::memory_order_relaxed);
                        }
                        return rectListBaseVariant;
                    }
                } else {
                    const auto it = rectListTargetVariants.find(normalizedSig);
                    if (it != rectListTargetVariants.end()) {
                        if (it->second.overlay) {
                            lru_detail::Telemetry().variantHits.fetch_add(
                                1ull, std::memory_order_relaxed);
                        }
                        return it->second.overlay;
                    }
                    if (rectListTargetVariants.size() >= kMaxTargetVariantsPerSlot) {
                        return {};
                    }
                }
                if (!rectListVariantFactory) {
                    return {};
                }
                factoryCopy = rectListVariantFactory;
                baseKeep = latest;
            }
            auto built = factoryCopy(*baseKeep, hasRequestedSig ? &normalizedSig : nullptr);
            const std::lock_guard lock(mutex);
            if (latest.get() != baseKeep.get()) {
                if (built) {
                    retired.push_back(std::move(built));
                }
                return {};
            }
            if (nowMs != 0ull) {
                lastUsedMs.store(nowMs, std::memory_order_relaxed);
                const uint64_t f3d = (frame3d == UINT64_MAX) ? CurrentPsoLruFrame3d() : frame3d;
                lastUsedFrame3d.store(f3d, std::memory_order_relaxed);
            }
            if (!hasRequestedSig) {
                if (!rectListBaseAttempted) {
                    rectListBaseAttempted = true;
                    rectListBaseVariant = std::move(built);
                } else if (built) {
                    retired.push_back(std::move(built));
                }
                return rectListBaseVariant;
            }
            const auto [it, inserted] = rectListTargetVariants.try_emplace(normalizedSig);
            if (inserted) {
                it->second.overlay = std::move(built);
                it->second.attempted = true;
            } else {
                it->second.attempted = true;
                if (it->second.overlay) {
                    if (built) {
                        retired.push_back(std::move(built));
                    }
                } else if (built) {
                    it->second.overlay = std::move(built);
                }
            }
            return it->second.overlay;
        } catch (...) {
            return {};
        }

        void AppendSubmissionObjects(std::vector<IUnknown*>& keepAlive) const
        {
            if (current.load(std::memory_order_acquire) == nullptr) {
                return;
            }
            const std::lock_guard lock(mutex);
            auto appendOne = [&keepAlive](const std::shared_ptr<const TranslatedOverlay>& ov) {
                if (!ov) {
                    return;
                }
                if (ov->pipeline) {
                    keepAlive.push_back(ov->pipeline.Get());
                }
                if (ov->root) {
                    keepAlive.push_back(ov->root.Get());
                }
            };
            appendOne(latest);
            for (const auto& kv : targetVariants) {
                appendOne(kv.second.overlay);
            }
            appendOne(rectListBaseVariant);
            for (const auto& kv : rectListTargetVariants) {
                appendOne(kv.second.overlay);
            }
            for (const auto& prev : retired) {
                appendOne(prev);
            }
        }

    private:
        static constexpr uint32_t kMaxLazyCompileRetries = 3u;
        static constexpr size_t kMaxTargetVariantsPerSlot = 16u;

        struct TargetVariantEntry {
            std::shared_ptr<const TranslatedOverlay> overlay;
            bool attempted = false;
        };

        // A draw can inspect the slot before the registration path arms it.
        std::atomic<bool> lazyCompileReady{false};
        std::atomic<bool> lazyCompileScheduled{false};
        std::atomic<bool> screenPassPriority{false};
        std::atomic<uint64_t> lastUsedMs{0ull};
        std::atomic<uint64_t> lastUsedFrame3d{0ull};
        std::atomic<uint32_t> evictCount{0u};
        std::function<HRESULT(uint64_t)> lazyCompileCallback;
        std::atomic<bool> urgentDemand{false};
        std::function<void()> pendingPromotion;
        std::atomic<HRESULT> lazyCompileHr{S_FALSE};
        uint64_t lazyCompileAttempt = 0u; // protected by mutex
        uint32_t lazyCompileRetries = 0u;
        ColorSpaceFactory colorSpaceFactory;
        TargetVariantFactory targetVariantFactory;
        RectListVariantFactory rectListVariantFactory;
        std::unordered_map<GraphicsTargetSignature, TargetVariantEntry, GraphicsTargetSignatureHash> targetVariants;
        std::shared_ptr<const TranslatedOverlay> rectListBaseVariant;
        std::unordered_map<GraphicsTargetSignature, TargetVariantEntry, GraphicsTargetSignatureHash> rectListTargetVariants;
        bool rectListBaseAttempted = false;
    };

    class TranslatedOverlayHandle {
    public:
        TranslatedOverlayHandle() = default;
        explicit TranslatedOverlayHandle(std::shared_ptr<TranslatedOverlaySlot> slot) noexcept
            : slot_(std::move(slot)) {}

        [[nodiscard]] const TranslatedOverlay* get() const noexcept
        {
            return slot_ ? slot_->LoadRaw() : nullptr;
        }

        [[nodiscard]] const TranslatedOverlay* operator->() const noexcept
        {
            return get();
        }

        [[nodiscard]] const TranslatedOverlay& operator*() const noexcept
        {
            return *get();
        }

        explicit operator bool() const noexcept
        {
            return get() != nullptr;
        }

        // A real title bind is a useful prewarm signal even before the
        // matching title root has been bound. Preparation uses the PSO spec.
        void RequestDemandPrewarm() const noexcept
        {
            if (!slot_ || slot_->LoadRaw()) return;
            slot_->PromotePendingCompile();
            (void)slot_->TriggerLazyCompile();
        }

        [[nodiscard]] const std::shared_ptr<TranslatedOverlaySlot>& Slot() const noexcept
        {
            return slot_;
        }

    private:
        std::shared_ptr<TranslatedOverlaySlot> slot_;
    };

    struct Binding {
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        const void* titleRoot = nullptr;
        uint8_t psoRenderFlags = 0u;
        std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedGraphicsPlan> translatedPlan;
        TranslatedOverlayHandle translatedOverlay;
    };

private:
    struct State {
        std::mutex mutex;
        std::unordered_map<const void*, std::shared_ptr<const Binding>> bindings;
        std::atomic<bool> idleTrimHookRegistered{false};
        std::atomic<uint64_t> cumulativeEvictedSlots{0ull};
        std::atomic<uint64_t> cumulativeEvictedPipelines{0ull};
    };

public:
    struct ColdEvictionStats {
        size_t residentBefore = 0u;
        size_t evictedSlots = 0u;
        size_t evictedPipelines = 0u;
    };
    GraphicsPipelineRegistry() : state_(std::make_shared<State>()) {}
    GraphicsPipelineRegistry(const GraphicsPipelineRegistry&) = delete;
    GraphicsPipelineRegistry& operator=(const GraphicsPipelineRegistry&) = delete;

    // Embed in the owner of the title-facing PSO identity. Destroy this
    // registration when that identity retires, before recycling its address.
    // Previously resolved recordings retain their own native references.
    class Registration {
    public:
        Registration() = default;
        ~Registration() { Reset(); }
        Registration(const Registration&) = delete;
        Registration& operator=(const Registration&) = delete;

        void Reset()
        {
            if (state_) {
                decltype(State::bindings)::node_type removed;
                {
                    const std::lock_guard lock(state_->mutex);
                    removed = state_->bindings.extract(key_);
                }
                state_.reset();
                key_ = nullptr;
            }
        }

    private:
        friend class GraphicsPipelineRegistry;
        std::shared_ptr<State> state_;
        const void* key_ = nullptr;
    };

    HRESULT RegisterCreatedPipeline(const void* titlePipeline, ID3D12PipelineState* nativePipeline,
                                    const void* titleRoot, ID3D12RootSignature* nativeRoot,
                                    Registration& registration,
                                    uint8_t psoRenderFlags = 0u,
                                    std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedGraphicsPlan> translatedPlan = {})
    {
        if (!titlePipeline || registration.state_) {
            return E_INVALIDARG;
        }
        if (nativePipeline) {
            if (!titleRoot || !nativeRoot) {
                return E_INVALIDARG;
            }
            Microsoft::WRL::ComPtr<IUnknown> pipelineDevice;
            HRESULT hr = nativePipeline->GetDevice(IID_PPV_ARGS(pipelineDevice.GetAddressOf()));
            if (FAILED(hr)) {
                return hr;
            }
            Microsoft::WRL::ComPtr<IUnknown> rootDevice;
            hr = nativeRoot->GetDevice(IID_PPV_ARGS(rootDevice.GetAddressOf()));
            if (FAILED(hr)) {
                return hr;
            }
            if (pipelineDevice.Get() != rootDevice.Get()) {
                return E_INVALIDARG;
            }
        }

        try {
            auto binding = std::make_shared<Binding>();
            binding->pipeline = nativePipeline;
            binding->root = nativeRoot;
            binding->titleRoot = titleRoot;
            binding->psoRenderFlags = psoRenderFlags;
            binding->translatedPlan = std::move(translatedPlan);
            binding->translatedOverlay = TranslatedOverlayHandle(std::make_shared<TranslatedOverlaySlot>());
            const std::lock_guard lock(state_->mutex);
            if (!state_->bindings.try_emplace(titlePipeline, binding).second) {
                return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
            }
            registration.state_ = state_;
            registration.key_ = titlePipeline;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }

    [[nodiscard]] std::shared_ptr<const Binding> Find(const void* titlePipeline) const
    {
        const std::lock_guard lock(state_->mutex);
        const auto found = state_->bindings.find(titlePipeline);
        return found == state_->bindings.end() ? nullptr : found->second;
    }

    bool AttachTranslatedLazyCompile(const void* titlePipeline, std::function<HRESULT(uint64_t)> callback,
                                     const TranslatedOverlaySlot* expectedSlot = nullptr)
    {
        const auto binding = Find(titlePipeline);
        if (!binding) {
            return false;
        }
        const auto& slot = binding->translatedOverlay.Slot();
        return slot && (!expectedSlot || slot.get() == expectedSlot) &&
            slot->SetLazyCompile(std::move(callback));
    }

    // Atomically attaches an asynchronously compiled or disk-cached translated DXIL
    // graphics/mesh PSO + synthesized root + plan without disturbing the fallback
    // title PSO identity or breaking non-translated draws on the same title PSO.
    HRESULT AttachTranslatedOverlay(
        const void* titlePipeline,
        ID3D12PipelineState* translatedPipeline,
        ID3D12RootSignature* translatedRoot,
        std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedGraphicsPlan> translatedPlan,
        bool isRectListVariant = false,
        uint64_t rectListGsSignatureHash = 0ull) noexcept
    {
        if (!titlePipeline || !translatedPipeline || !translatedRoot || !translatedPlan) {
            return E_INVALIDARG;
        }
        try {
            auto overlay = std::make_shared<TranslatedOverlay>();
            overlay->pipeline = translatedPipeline;
            overlay->root = translatedRoot;
            overlay->plan = std::move(translatedPlan);
            overlay->isRectListVariant = isRectListVariant;
            overlay->rectListGsSignatureHash = rectListGsSignatureHash;
            const std::lock_guard lock(state_->mutex);
            const auto found = state_->bindings.find(titlePipeline);
            if (found == state_->bindings.end() || !found->second) {
                return E_NOINTERFACE;
            }
            std::shared_ptr<TranslatedOverlaySlot> slot = found->second->translatedOverlay.Slot();
            if (!slot) {
                slot = std::make_shared<TranslatedOverlaySlot>();
                auto updated = std::make_shared<Binding>(*found->second);
                updated->translatedOverlay = TranslatedOverlayHandle(slot);
                found->second = std::move(updated);
            }
            slot->Publish(std::move(overlay));
            return S_OK;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (...) {
            return E_FAIL;
        }
    }

    // Returns true on the first call for this registry instance so the caller
    // can wire its per-device idle-trim hook into TranslatedPipelineLibrary once.
    [[nodiscard]] bool MarkIdleTrimHookRegistered() const noexcept
    {
        return !state_->idleTrimHookRegistered.exchange(true, std::memory_order_acq_rel);
    }

    // Resident cumulative counterpart to the per-call ColdEvictionStats.
    // residentBefore is only meaningful per EvictColdOverlays call and stays
    // zero here; only the evicted slot and pipeline totals accumulate.
    [[nodiscard]] ColdEvictionStats CumulativeColdEvictionStats() const noexcept
    {
        ColdEvictionStats stats{};
        stats.evictedSlots = static_cast<size_t>(
            state_->cumulativeEvictedSlots.load(std::memory_order_relaxed));
        stats.evictedPipelines = static_cast<size_t>(
            state_->cumulativeEvictedPipelines.load(std::memory_order_relaxed));
        return stats;
    }

    // Evicts cold graphics overlays idle for >= idleThresholdFrames (3D frames)
    // and >= idleThresholdMs (wall clock), scaled by per-slot reload backoff
    // (1x / 2x / 4x), while never evicting before 3D frames begin (curFrame3d == 0),
    // preserving at least minResidentSlots most-recently-used resident slots, and
    // skipping any slot currently referenced by an active recording or caller
    // (use_count > 1).
    ColdEvictionStats EvictColdOverlays(
        uint64_t nowMs,
        uint64_t idleThresholdMs,
        size_t minResidentSlots,
        size_t maxEvictCount = 128u,
        uint64_t curFrame3d = UINT64_MAX,
        uint64_t idleThresholdFrames = UINT64_MAX) const noexcept
    try
    {
        ColdEvictionStats stats{};
        const bool forcedEvict = (idleThresholdMs == 0ull && idleThresholdFrames == UINT64_MAX);
        const uint64_t effectiveIdleFrames = forcedEvict
            ? 0ull
            : ((idleThresholdFrames == UINT64_MAX)
                   ? CurrentPsoLruIdleThresholdFrames()
                   : idleThresholdFrames);
        const uint64_t effectiveFrame3d =
            (curFrame3d == UINT64_MAX) ? CurrentPsoLruFrame3d() : curFrame3d;
        // Never evict during boot/menus before 3D gameplay frames have begun.
        if (effectiveIdleFrames > 0ull && effectiveFrame3d == 0ull) {
            return stats;
        }
        struct Candidate {
            std::shared_ptr<TranslatedOverlaySlot> slot;
            uint64_t lastUsedFrame3d = 0ull;
            uint64_t lastUsedMs = 0ull;
        };
        std::vector<Candidate> candidates;
        {
            const std::lock_guard lock(state_->mutex);
            candidates.reserve(state_->bindings.size());
            for (const auto& kv : state_->bindings) {
                if (!kv.second) {
                    continue;
                }
                const auto& slot = kv.second->translatedOverlay.Slot();
                if (slot && slot->HasOverlay()) {
                    candidates.push_back(Candidate{slot, slot->LastUsedFrame3d(), slot->LastUsedMs()});
                }
            }
        }
        stats.residentBefore = candidates.size();
        if (candidates.size() <= minResidentSlots) {
            return stats;
        }
        const size_t budget = candidates.size() - minResidentSlots;
        std::sort(candidates.begin(), candidates.end(),
            [](const Candidate& a, const Candidate& b) noexcept {
                if (a.lastUsedFrame3d != b.lastUsedFrame3d) {
                    return a.lastUsedFrame3d < b.lastUsedFrame3d;
                }
                return a.lastUsedMs < b.lastUsedMs;
            });
        std::vector<std::shared_ptr<const TranslatedOverlay>> dropped;
        dropped.reserve((std::min)(budget, maxEvictCount ? maxEvictCount : budget));
        for (const auto& cand : candidates) {
            if (stats.evictedSlots >= budget ||
                (maxEvictCount != 0u && stats.evictedSlots >= maxEvictCount)) {
                break;
            }
            if (effectiveIdleFrames > 0ull) {
                if (effectiveFrame3d < cand.lastUsedFrame3d ||
                    (effectiveFrame3d - cand.lastUsedFrame3d) < effectiveIdleFrames) {
                    break;
                }
            }
            if (idleThresholdMs > 0ull) {
                if (cand.lastUsedMs == 0ull || nowMs < cand.lastUsedMs ||
                    (nowMs - cand.lastUsedMs) < idleThresholdMs) {
                    if (effectiveIdleFrames == 0ull) {
                        break;
                    }
                    continue;
                }
            }
            if (cand.slot->TryEvictIfIdle(
                    nowMs, idleThresholdMs, effectiveFrame3d, effectiveIdleFrames,
                    dropped, stats.evictedPipelines)) {
                ++stats.evictedSlots;
            }
        }
        // Resident cumulative: updated even when trace output is disabled.
        if (stats.evictedSlots > 0u) {
            state_->cumulativeEvictedSlots.fetch_add(
                static_cast<uint64_t>(stats.evictedSlots), std::memory_order_relaxed);
        }
        if (stats.evictedPipelines > 0u) {
            state_->cumulativeEvictedPipelines.fetch_add(
                static_cast<uint64_t>(stats.evictedPipelines), std::memory_order_relaxed);
        }
        // Release dropped COM pipeline references outside all registry and slot locks.
        dropped.clear();
        return stats;
    }
    catch (...) {
        return {};
    }

private:
    std::shared_ptr<State> state_;
};

// Title-facing ID3D12PipelineState proxy carrying aligned compatibility storage.
// The bridge keeps inline command-stream writes disabled for every list
// receiving this identity before title code reads it.
//
// Title bind paths copy these aligned, readable blocks to the active command
// list before selecting the slow bind path (when cursor >= fastLimit).
// The blocks contain zero-initialized compatibility storage and carry no Xbox
// packet encoding.
// When a native Desktop PSO exists, it goes to native APIs via the registry binding.
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324) // Padding at the aligned title ABI field is intentional.
#endif
class GraphicsPipelineView final : public ID3D12PipelineState {
public:
    static constexpr GUID kProxyIid = {
        0x6c4f91a2u, 0x8b3eu, 0x4d17u, {0x9au, 0x52u, 0x31u, 0xc8u, 0x04u, 0x7eu, 0x99u, 0x2bu}};

    static HRESULT Create(GraphicsPipelineRegistry& registry, ID3D12PipelineState* nativePipeline,
                          const void* titleRoot, ID3D12RootSignature* nativeRoot, REFIID iid, void** out,
                          uint8_t psoRenderFlags = 0u,
                          std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedGraphicsPlan> translatedPlan = {})
    {
        GraphicsPipelineView* view = nullptr;
        const HRESULT createHr = Allocate(nativePipeline, /*requireNativePipeline=*/true, iid, out, view);
        if (FAILED(createHr)) {
            return createHr;
        }
        auto* identity = static_cast<ID3D12PipelineState*>(view);
        const HRESULT hr = registry.RegisterCreatedPipeline(identity, nativePipeline, titleRoot, nativeRoot,
            view->registration_, psoRenderFlags,
            std::move(translatedPlan));
        if (FAILED(hr)) {
            view->Release();
            return hr;
        }
        *out = identity;
        return S_OK;
    }

    static HRESULT CreatePending(GraphicsPipelineRegistry& registry,
                                 const void* titleRoot, ID3D12RootSignature* nativeRoot,
                                 REFIID iid, void** out,
                                 uint8_t psoRenderFlags = 0u,
                                 std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedGraphicsPlan> translatedPlan = {})
    {
        GraphicsPipelineView* view = nullptr;
        const HRESULT createHr = Allocate(nullptr, /*requireNativePipeline=*/false, iid, out, view);
        if (FAILED(createHr)) {
            return createHr;
        }
        if (nativeRoot) {
            if (FAILED(nativeRoot->GetDevice(IID_PPV_ARGS(view->device_.GetAddressOf())))) {
                view->device_.Reset();
            }
        }
        auto* identity = static_cast<ID3D12PipelineState*>(view);
        const HRESULT hr = registry.RegisterCreatedPipeline(identity, nullptr, titleRoot, nativeRoot,
            view->registration_, psoRenderFlags,
            std::move(translatedPlan));
        if (FAILED(hr)) {
            view->Release();
            return hr;
        }
        *out = identity;
        return S_OK;
    }

    static bool TryUnwrapPageable(ID3D12Pageable* object, ID3D12Pageable*& outNative) noexcept
    {
        outNative = nullptr;
        if (!object) {
            return false;
        }
        void* rawView = nullptr;
        if (SUCCEEDED(object->QueryInterface(kProxyIid, &rawView)) && rawView) {
            auto* view = static_cast<GraphicsPipelineView*>(rawView);
            outNative = view->desktop_.Get();
            view->Release();
            return true;
        }
        return false;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (iid == kProxyIid) {
            *out = this;
            AddRef();
            return S_OK;
        } else if (iid == __uuidof(IUnknown)) {
            *out = static_cast<IUnknown*>(this);
        } else if (iid == __uuidof(ID3D12Object)) {
            *out = static_cast<ID3D12Object*>(this);
        } else if (iid == __uuidof(ID3D12DeviceChild)) {
            *out = static_cast<ID3D12DeviceChild*>(this);
        } else if (iid == __uuidof(ID3D12Pageable)) {
            *out = static_cast<ID3D12Pageable*>(this);
        } else if (iid == __uuidof(ID3D12PipelineState)) {
            *out = static_cast<ID3D12PipelineState*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG remaining = --references_;
        if (remaining == 0) {
            delete this;
        }
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* size, void* data) override
    {
        if (desktop_) {
            return desktop_->GetPrivateData(guid, size, data);
        }
        if (!size) {
            return E_INVALIDARG;
        }
        const std::lock_guard lock(privateDataMutex_);
        for (const auto& entry : privateData_) {
            if (!IsEqualGUID(entry.guid, guid)) {
                continue;
            }
            if (entry.isInterface) {
                constexpr UINT required = static_cast<UINT>(sizeof(IUnknown*));
                if (!data) {
                    *size = required;
                    return S_OK;
                }
                if (*size < required) {
                    *size = required;
                    return DXGI_ERROR_MORE_DATA;
                }
                *size = required;
                IUnknown* ifacePtr = entry.iface.Get();
                if (ifacePtr) {
                    ifacePtr->AddRef();
                }
                std::memcpy(data, &ifacePtr, sizeof(ifacePtr));
                return S_OK;
            }
            const UINT required = static_cast<UINT>(entry.bytes.size());
            if (!data) {
                *size = required;
                return S_OK;
            }
            if (*size < required) {
                *size = required;
                return DXGI_ERROR_MORE_DATA;
            }
            *size = required;
            if (required > 0u) {
                std::memcpy(data, entry.bytes.data(), required);
            }
            return S_OK;
        }
        *size = 0u;
        return DXGI_ERROR_NOT_FOUND;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT size, const void* data) override
    {
        if (desktop_) {
            return desktop_->SetPrivateData(guid, size, data);
        }
        if (size > 0u && !data) {
            return E_INVALIDARG;
        }
        try {
            std::vector<std::byte> copy;
            if (size > 0u) {
                copy.resize(size);
                std::memcpy(copy.data(), data, size);
            }
            const std::lock_guard lock(privateDataMutex_);
            ErasePrivateDataLocked(guid);
            if (size > 0u) {
                PrivateDataEntry entry;
                entry.guid = guid;
                entry.isInterface = false;
                entry.bytes = std::move(copy);
                privateData_.push_back(std::move(entry));
            }
            return S_OK;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* data) override
    {
        if (desktop_) {
            return desktop_->SetPrivateDataInterface(guid, data);
        }
        try {
            const std::lock_guard lock(privateDataMutex_);
            ErasePrivateDataLocked(guid);
            if (data) {
                PrivateDataEntry entry;
                entry.guid = guid;
                entry.isInterface = true;
                entry.iface = const_cast<IUnknown*>(data);
                privateData_.push_back(std::move(entry));
            }
            return S_OK;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
    }

    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR name) override
    {
        if (desktop_) {
            return desktop_->SetName(name);
        }
        static constexpr GUID kDebugObjectNameW = {
            0x429b8c22u, 0x9188u, 0x4b0cu, {0x87u, 0x42u, 0xacu, 0xb0u, 0xbfu, 0x85u, 0xc2u, 0x00u}};
        if (!name) {
            return SetPrivateData(kDebugObjectNameW, 0u, nullptr);
        }
        const size_t chars = std::wcslen(name);
        if (chars > (static_cast<size_t>((std::numeric_limits<UINT>::max)()) / sizeof(wchar_t))) {
            return E_INVALIDARG;
        }
        const UINT byteSize = static_cast<UINT>(chars * sizeof(wchar_t));
        if (byteSize == 0u) {
            return SetPrivateData(kDebugObjectNameW, 0u, nullptr);
        }
        return SetPrivateData(kDebugObjectNameW, byteSize, name);
    }

    HRESULT STDMETHODCALLTYPE GetDevice(REFIID iid, void** out) override
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (desktop_) {
            return desktop_->GetDevice(iid, out);
        }
        if (device_) {
            return device_->QueryInterface(iid, out);
        }
        return E_FAIL;
    }

    HRESULT STDMETHODCALLTYPE GetCachedBlob(ID3DBlob** out) override
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (desktop_) {
            return desktop_->GetCachedBlob(out);
        }
        return E_NOTIMPL;
    }

private:
    struct PrivateDataEntry {
        GUID guid{};
        bool isInterface = false;
        Microsoft::WRL::ComPtr<IUnknown> iface;
        std::vector<std::byte> bytes;
    };

    void ErasePrivateDataLocked(REFGUID guid) noexcept
    {
        for (size_t i = 0u; i < privateData_.size(); ++i) {
            if (IsEqualGUID(privateData_[i].guid, guid)) {
                privateData_.erase(privateData_.begin() + static_cast<std::ptrdiff_t>(i));
                return;
            }
        }
    }

    static HRESULT Allocate(ID3D12PipelineState* nativePipeline, bool requireNativePipeline,
                            REFIID iid, void** out, GraphicsPipelineView*& view)
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (iid != __uuidof(ID3D12PipelineState)) {
            return E_NOINTERFACE;
        }
        if (requireNativePipeline && !nativePipeline) {
            return E_INVALIDARG;
        }
        auto* candidate = new (std::nothrow) GraphicsPipelineView(nativePipeline);
        if (!candidate) {
            return E_OUTOFMEMORY;
        }
        // Verify the compiler's COM subobject and member layout before
        // exposing the address to the title's aligned loads.
        const auto address = reinterpret_cast<std::uintptr_t>(static_cast<ID3D12PipelineState*>(candidate));
        if ((address & 0xF) != 0 ||
            reinterpret_cast<std::uintptr_t>(candidate->cacheStorage_.data()) != address + 0x10) {
            candidate->Release();
            return E_UNEXPECTED;
        }
        view = candidate;
        return S_OK;
    }

    explicit GraphicsPipelineView(ID3D12PipelineState* desktop) noexcept : desktop_(desktop) {}
    ~GraphicsPipelineView() = default;

    std::atomic<ULONG> references_{1};
    alignas(16) const std::array<std::byte, 0x20> cacheStorage_{};
    Microsoft::WRL::ComPtr<ID3D12PipelineState> desktop_;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    GraphicsPipelineRegistry::Registration registration_;
    mutable std::mutex privateDataMutex_;
    std::vector<PrivateDataEntry> privateData_;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

// Per Direct list. A recording retains every distinct pair it used, even
// after the title releases its PSO. AppendSubmissionObjects passes that
// ownership to the queue fence before the next successful native Reset.
class GraphicsPipelineRecording {
public:
    HRESULT RecordPipeline(ID3D12GraphicsCommandList* list, const ScarlettCommandStream& stream,
                           const GraphicsPipelineRegistry& registry, const void* titlePipeline)
    {
        if (list_ && (list_ != list || stream_ != &stream)) {
            return E_INVALIDARG;
        }
        const HRESULT streamHr = detail::ValidateVtableRecording(stream);
        if (FAILED(streamHr)) {
            return streamHr;
        }
        auto binding = registry.Find(titlePipeline);
        if (!binding) {
            return E_NOINTERFACE;
        }
        if (!binding->pipeline) {
            if (!list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
                return E_INVALIDARG;
            }
            if (binding->root) {
                const HRESULT rootHr = detail::ValidateGraphicsBinding(list, binding->root.Get());
                if (FAILED(rootHr)) {
                    return rootHr;
                }
            }
        }
        const bool add = std::find(retained_.begin(), retained_.end(), binding) == retained_.end();
        if (add) {
            try {
                retained_.push_back(binding);
            } catch (const std::bad_alloc&) {
                return E_OUTOFMEMORY;
            } catch (const std::length_error&) {
                return E_OUTOFMEMORY;
            }
        }
        if (binding->pipeline) {
            const HRESULT hr = BindGraphicsPipeline(list, binding->pipeline.Get());
            if (FAILED(hr)) {
                if (add) {
                    retained_.pop_back();
                }
                return hr;
            }
        }
        list_ = list;
        stream_ = &stream;
        active_ = std::move(binding);
        return S_OK;
    }

    HRESULT RecordRootSignature(ID3D12GraphicsCommandList* list, const void* titleRoot) const
    {
        if (!active_ || active_->titleRoot != titleRoot) {
            return E_NOINTERFACE;
        }
        if (list_ != list) {
            return E_INVALIDARG;
        }
        const HRESULT hr = detail::ValidateVtableRecording(*stream_);
        if (FAILED(hr)) {
            return hr;
        }
        if (!active_->root) {
            return active_->pipeline ? E_INVALIDARG : S_OK;
        }
        return BindGraphicsRootSignature(list, active_->root.Get());
    }

    [[nodiscard]] const std::shared_ptr<const GraphicsPipelineRegistry::Binding>& Active() const noexcept
    {
        return active_;
    }

    void BeginNativeSegment(ID3D12GraphicsCommandList* list, bool restorePipeline) noexcept
    {
        if (!list_) return;
        list_ = list;
        if (restorePipeline && active_ && active_->pipeline) list->SetPipelineState(active_->pipeline.Get());
    }

    bool RetainOverlay(const std::shared_ptr<const GraphicsPipelineRegistry::TranslatedOverlay>& overlay) noexcept
    {
        if (!overlay || overlay.get() == lastRetainedOverlay_) {
            return true;
        }
        for (const auto& existing : retainedOverlays_) {
            if (existing.get() == overlay.get()) {
                lastRetainedOverlay_ = overlay.get();
                return true;
            }
        }
        try {
            retainedOverlays_.push_back(overlay);
            lastRetainedOverlay_ = overlay.get();
            return true;
        } catch (...) {
            return false;
        }
    }

    void AppendSubmissionObjects(std::vector<IUnknown*>& keepAlive) const
    {
        for (const auto& binding : retained_) {
            if (binding->pipeline) {
                keepAlive.push_back(binding->pipeline.Get());
            }
            if (binding->root) {
                keepAlive.push_back(binding->root.Get());
            }
            if (const auto& slot = binding->translatedOverlay.Slot()) {
                slot->AppendSubmissionObjects(keepAlive);
            }
        }
        for (const auto& ov : retainedOverlays_) {
            if (!ov) {
                continue;
            }
            if (ov->pipeline) {
                keepAlive.push_back(ov->pipeline.Get());
            }
            if (ov->root) {
                keepAlive.push_back(ov->root.Get());
            }
        }
    }

    void Reset() noexcept
    {
        active_.reset();
        retained_.clear();
        retainedOverlays_.clear();
        lastRetainedOverlay_ = nullptr;
        list_ = nullptr;
        stream_ = nullptr;
    }

private:
    ID3D12GraphicsCommandList* list_ = nullptr;
    const ScarlettCommandStream* stream_ = nullptr;
    std::shared_ptr<const GraphicsPipelineRegistry::Binding> active_;
    std::vector<std::shared_ptr<const GraphicsPipelineRegistry::Binding>> retained_;
    std::vector<std::shared_ptr<const GraphicsPipelineRegistry::TranslatedOverlay>> retainedOverlays_;
    const GraphicsPipelineRegistry::TranslatedOverlay* lastRetainedOverlay_ = nullptr;
};

} // namespace pc_compat::scarlett_pipeline
