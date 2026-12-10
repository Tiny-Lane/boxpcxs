#pragma once

#include "../d3d12_xs_abi.h"
#include "../scarlett_attachment_binding.h"
#include "../scarlett_command_recording.h"
#include "../scarlett_command_stream.h"
#include "../scarlett_command_submission.h"
#include "../scarlett_compute_binding.h"
#include "../scarlett_descriptor_bridge.h"
#include "../scarlett_frame_timing.h"
#include "../scarlett_gpu_shared_memory.h"
#include "../scarlett_object_private_data.h"
#include "../scarlett_vertex_binding.h"
#include "../../common/scarlett_native_unwrap.h"
#include "../../common/runtime_context.h"
#include "../scarlett_pipeline_binding.h"
#include "../scarlett_present.h"
#include "../scarlett_resource_format_policy.h"
#include "../scarlett_resource_proxy.h"
#include "../scarlett_resource_registry.h"
#include "../scarlett_srv_backing.h"
#include "../scarlett_sync_diagnostics.h"
#include "../scarlett_timestamp_readback.h"
#include "../memory/scarlett_mapped_identity.h"
#include "../memory/scarlett_translated_page_directory.h"
#include "../memory/scarlett_writable_buffer_use.h"
#include "../memory/scarlett_write_watch_journal.h"
#include "../uma_upload/uma_upload_memory.h"
#include "../uma_upload/uma_upload_layout.h"
#include "../uma_upload/uma_upload_uploader.h"
#include "../uma_upload/uma_upload_recorder.h"
#include "../scarlett_vram_budget.h"
#include "../translated/translated_graphics_bridge.h"
#include "../translated/translated_indirect_clamp.h"
#include "cmdlist/cmdlist_texture_states.h"
#include "../../debug_trace.h"

#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <deque>
#include <cwchar>
#include <intrin.h>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pc_compat {

class ColdWritableBufferFamilies;
struct ComputeShaderInspection;

inline constexpr UINT kMaxTrackedDescriptorBytes = 64u;

namespace detail {
inline bool SehCopyCurrentProcessMemory(void* dest, const void* src, SIZE_T byteCount) noexcept
{
    return byteCount != 0u && SafeReadUmaBytes(src, dest, byteCount);
}
} // namespace detail

} // namespace pc_compat

namespace pc_compat::d3d12_internal {

size_t FormatLastSyncTimeoutForCrash(char* out, size_t capacity) noexcept;
using Microsoft::WRL::ComPtr;
namespace pipeline_binding = pc_compat::scarlett_pipeline;

// ---------------------------------------------------------------------------
// Inline Environment, Trace, and ABI Helpers
// ---------------------------------------------------------------------------

__declspec(noinline) inline bool FastSehCopyCurrentProcessMemory(
    void* dst, const void* src, SIZE_T byteCount) noexcept
{
    if (!dst || !src || byteCount == 0u) {
        return false;
    }
    __try {
        std::memcpy(dst, src, byteCount);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool ShouldBypassEnvVarCache() noexcept
{
    // Cache env lookups uniformly across all processes (zero exe-name branching).
    // Runtime env toggles opt in at startup via PC_COMPAT_D3D12_DYNAMIC_CONFIG=1.
    static const bool s_dynamicConfig = []() noexcept -> bool {
        wchar_t value[2]{};
        return ::GetEnvironmentVariableW(L"PC_COMPAT_D3D12_DYNAMIC_CONFIG", value, 2u) == 1u &&
               value[0] == L'1';
    }();
    return s_dynamicConfig;
}

constexpr uint64_t EnvVarNameHash(const wchar_t* s) noexcept
{
    uint64_t h = 14695981039346656037ull;
    if (!s) {
        return h;
    }
    while (*s) {
        h ^= static_cast<uint64_t>(*s++);
        h *= 1099511628211ull;
    }
    return h;
}

inline bool EnabledUncached(const wchar_t* variable) noexcept
{
    if (!variable) {
        return false;
    }
    wchar_t value[2]{};
    return GetEnvironmentVariableW(variable, value, 2) == 1 && value[0] == L'1';
}

inline bool Enabled(const wchar_t* variable) noexcept
{
    if (!variable) {
        return false;
    }
    if (ShouldBypassEnvVarCache()) {
        return EnabledUncached(variable);
    }
#define PC_COMPAT_KNOWN_ENV_CASE(NAME_LITERAL)                                                     \
    case EnvVarNameHash(NAME_LITERAL):                                                             \
        if (std::wcscmp(variable, NAME_LITERAL) == 0) {                                            \
            static const bool s_val = EnabledUncached(NAME_LITERAL);                               \
            return s_val;                                                                          \
        }                                                                                          \
        break
    switch (EnvVarNameHash(variable)) {
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_TRACE_ATTACHMENT_WRITES");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_TRACE_LIST_IDENTITY");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_DEBUG");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_PHASE_PROFILE");
    default:
        break;
    }
#undef PC_COMPAT_KNOWN_ENV_CASE

    static SRWLOCK s_fallbackLock = SRWLOCK_INIT;
    static std::unordered_map<std::wstring, bool> s_fallbackCache;
    try {
        std::wstring key(variable);
        AcquireSRWLockShared(&s_fallbackLock);
        const auto it = s_fallbackCache.find(key);
        if (it != s_fallbackCache.end()) {
            const bool v = it->second;
            ReleaseSRWLockShared(&s_fallbackLock);
            return v;
        }
        ReleaseSRWLockShared(&s_fallbackLock);

        const bool v = EnabledUncached(variable);
        AcquireSRWLockExclusive(&s_fallbackLock);
        s_fallbackCache.emplace(std::move(key), v);
        ReleaseSRWLockExclusive(&s_fallbackLock);
        return v;
    } catch (...) {
        return EnabledUncached(variable);
    }
}

inline bool DredDiagnosticsEnabled() noexcept
{
    static const bool enabled = EnabledUncached(L"PC_COMPAT_D3D12_DRED");
    return enabled;
}

inline bool RecentOpTraceEnabled() noexcept
{
    static const bool enabled = DredDiagnosticsEnabled() || sync_diag::ActiveRing() != nullptr;
    return enabled;
}

// Effective runtime diagnostic state (actual enabled capabilities, not just env intent).
void SetDredSettingsActive(bool active) noexcept;
bool IsDredSettingsActive() noexcept;
bool IsEffectiveDredEnabled() noexcept;
bool IsEffectiveSyncDiagEnabled() noexcept;

struct TdrRegistrySnapshot {
    bool queried = false;
    bool hasTdrLevel = false;
    DWORD tdrLevel = 0u;
    bool hasTdrDelay = false;
    DWORD tdrDelay = 0u;
    bool hasTdrDdiDelay = false;
    DWORD tdrDdiDelay = 0u;
};

TdrRegistrySnapshot QueryTdrRegistrySettings() noexcept;

// Always-on lightweight submit + fence metadata ring (independent of PC_COMPAT_D3D12_DRED).
struct AlwaysOnSubmitEntry {
    static constexpr size_t kMaxCapturedLists = 8u;
    uint64_t submitSeq = 0ull;
    DWORD tid = 0u;
    UINT64 tickMs = 0ull;
    const void* queueWrapperPtr = nullptr;
    const void* queueNativePtr = nullptr;
    UINT queueType = 99u;
    UINT64 lastSubmittedFence = 0ull;
    UINT64 completedFenceAtSubmit = 0ull;
    UINT64 frameToken = 0ull;
    UINT flags = 0u;
    UINT totalLists = 0u;
    UINT capturedLists = 0u;
    std::array<const void*, kMaxCapturedLists> nativeListPtrs{};
    std::array<UINT64, kMaxCapturedLists> recordingGenerations{};
};

struct AlwaysOnSubmitQueueTotals {
    uint64_t directSubmits = 0ull;
    uint64_t computeSubmits = 0ull;
    uint64_t copySubmits = 0ull;
    uint64_t otherSubmits = 0ull;
};

void RecordAlwaysOnQueueSubmit(
    const void* queueWrapperPtr,
    const void* queueNativePtr,
    D3D12_COMMAND_LIST_TYPE queueType,
    UINT64 lastSubmittedFence,
    UINT64 completedFenceAtSubmit,
    UINT count,
    ID3D12CommandList* const* nativeLists,
    const UINT64* recordingGenerations,
    UINT64 frameToken,
    UINT flags) noexcept;
AlwaysOnSubmitQueueTotals SnapshotAlwaysOnSubmitTotals() noexcept;
size_t CopyRecentAlwaysOnSubmits(
    D3D12_COMMAND_LIST_TYPE queueType,
    AlwaysOnSubmitEntry* outEntries,
    size_t maxEntries,
    uint64_t* outTotalForType = nullptr) noexcept;
void FormatAlwaysOnSubmitAndFenceForensics(ID3D12Device* filterDevice, std::string& out) noexcept;

struct SubmissionSoundnessCounters {
    std::atomic<uint64_t> readbackStaleDropped{0ull};
    std::atomic<uint64_t> deferredWriteCancelledOnRemap{0ull};
    std::atomic<uint64_t> roGuardExternalProtectReconciled{0ull};
    std::atomic<uint64_t> unscannedUavWritersObserved{0ull};
    std::atomic<uint64_t> emptyListsSkipped{0ull};
    std::atomic<uint64_t> emptyListProbeFailures{0ull};
    std::atomic<uint64_t> crossQueueFastPathSkips{0ull};
    std::atomic<uint64_t> directCbvFallbackFenceTracked{0ull};
};

inline SubmissionSoundnessCounters& GetSubmissionSoundnessCounters() noexcept
{
    static SubmissionSoundnessCounters s_counters{};
    return s_counters;
}

// Lazy cross-queue hazard detection and lock-free solo-queue fast path for
// Direct/Compute serialization (implemented in queue_async_sync.cpp).
bool HasObservedMultiQueueDirectCompute(ID3D12Device* device) noexcept;
bool TryBeginCrossQueueSoloFastPath(
    ID3D12Device* device,
    ID3D12CommandQueue* nativeQueue,
    D3D12_COMMAND_LIST_TYPE queueType) noexcept;
void EndCrossQueueSoloFastPath() noexcept;

void RegisterTelemetryDescriptorBridge(const std::shared_ptr<pc_compat::ScarlettDescriptorBridge>& bridge) noexcept;
void FormatTranslatedRtvMismatchSummary(char* outBuf, size_t outBufSize) noexcept;
void AccumulateTranslatedComputePsoDropSample(
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry* entry,
    const void* titlePso,
    bool indirect) noexcept;
void FormatTranslatedComputeDropSummary(char* outBuf, size_t outBufSize) noexcept;

inline UINT SanitizeSrvComponentMapping(UINT mapping) noexcept
{
    if ((mapping & ~0x1FFFu) != 0u ||
        (mapping & D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES) == 0u) {
        return D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    }
    for (UINT lane = 0u; lane < 4u; ++lane) {
        if (D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(lane, mapping) >
            D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1) {
            return D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        }
    }
    return mapping;
}

inline UINT_PTR ResolveCallerRva(void* caller) noexcept
{
    HMODULE module = nullptr;
    if (!caller || !GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(caller), &module) || !module) {
        return 0;
    }
    return reinterpret_cast<UINT_PTR>(caller) - reinterpret_cast<UINT_PTR>(module);
}

inline bool ShouldSampleTrace(std::atomic<UINT64>& counter, UINT64& sampleOut) noexcept
{
    const UINT64 sample = counter.fetch_add(1u, std::memory_order_relaxed) + 1u;
    sampleOut = sample;
    return sample <= 16u || (sample & (sample - 1u)) == 0u;
}

inline size_t PhaseProfileThreadStripeIndex() noexcept
{
    static std::atomic<size_t> s_next{0u};
    static thread_local const size_t tlStripe = s_next.fetch_add(1u, std::memory_order_relaxed);
    return tlStripe;
}

// Cache-line-isolated 64-bit atomic counter (explicit 64-byte stride without
// over-alignment so embedding structs never trigger MSVC C4324 under /W4 /WX).
struct CacheLineAtomicU64 {
    std::atomic<UINT64> value{0ull};
    uint8_t pad_[64u - sizeof(std::atomic<UINT64>)]{};

    UINT64 load(std::memory_order order = std::memory_order_relaxed) const noexcept
    {
        return value.load(order);
    }

    UINT64 fetch_add(UINT64 delta, std::memory_order order = std::memory_order_relaxed) noexcept
    {
        return value.fetch_add(delta, order);
    }
};
static_assert(sizeof(CacheLineAtomicU64) == 64u);

// 16-stripe cache-line-isolated atomic counter for hot multi-threaded phase
// metrics: each worker thread updates its own cache line (zero false sharing
// and zero cross-core cache-line bouncing), while telemetry reads sum stripes.
template<size_t kStripes = 16u>
struct StripedAtomicU64 {
    static_assert((kStripes & (kStripes - 1u)) == 0u && kStripes > 0u);
    std::array<CacheLineAtomicU64, kStripes> stripes_{};

    std::atomic<UINT64>& LocalAtomic() noexcept
    {
        return stripes_[PhaseProfileThreadStripeIndex() & (kStripes - 1u)].value;
    }

    UINT64 fetch_add(UINT64 delta, std::memory_order order = std::memory_order_relaxed) noexcept
    {
        return LocalAtomic().fetch_add(delta, order);
    }

    UINT64 load(std::memory_order order = std::memory_order_relaxed) const noexcept
    {
        UINT64 total = 0ull;
        for (size_t i = 0u; i < kStripes; ++i) {
            total += stripes_[i].value.load(order);
        }
        return total;
    }
};
static_assert(sizeof(StripedAtomicU64<16u>) == 16u * 64u);

struct PhaseProfileCounters {
    // Unconditional real-work progress heartbeat (always ticks even when PHASE_PROFILE=0)
    // so WaitForRetained / WaitForSeqLocked distinguish active scene-load recording/prep
    // from genuine deadlocks without waiting on profiling flags.
    StripedAtomicU64<16u> unconditionalWorkHeartbeat{};
    // Hot multi-threaded recording/descriptor/material counters (striped per cache line).
    StripedAtomicU64<16u> closeCount{};
    StripedAtomicU64<16u> closeRefreshTicks{};
    StripedAtomicU64<16u> closeNativeTicks{};
    // Recording attempts and emitted indirect chunks, not executed GPU work.
    StripedAtomicU64<16u> graphicsRecordingAttempts{};
    StripedAtomicU64<16u> computeRecordingAttempts{};
    StripedAtomicU64<16u> indirectRecordingAttempts{};
    StripedAtomicU64<16u> indirectComputeChunks{};
    StripedAtomicU64<16u> computeDispatchCount{};
    StripedAtomicU64<16u> computeDispatchTicks{};
    StripedAtomicU64<16u> computeSubUdResolveTicks{};
    StripedAtomicU64<16u> computeSubTblUmaTicks{};
    StripedAtomicU64<16u> computeSubMatDirtyTicks{};
    StripedAtomicU64<16u> computeSubBindlessUmaTicks{};
    StripedAtomicU64<16u> computeSubUavShadowTicks{};
    StripedAtomicU64<16u> computeSubNativeRecTicks{};
    StripedAtomicU64<16u> computeSubUavReadbackTicks{};
    StripedAtomicU64<16u> computeSubFallbackTicks{};
    StripedAtomicU64<16u> computeSubSlotMemoryTicks{};
    StripedAtomicU64<16u> cbvStageCount{};
    StripedAtomicU64<16u> cbvStageTicks{};
    StripedAtomicU64<16u> srvWriteCount{};
    StripedAtomicU64<16u> srvWriteTicks{};
    StripedAtomicU64<16u> copyDescCount{};
    StripedAtomicU64<16u> copyDescTicks{};

    // Queue-submission and pass counters (each isolated on its own 64-byte cache line).
    CacheLineAtomicU64 execListsCount{};
    CacheLineAtomicU64 execListsTicks{};
    CacheLineAtomicU64 execListsFailedCount{};
    CacheLineAtomicU64 execListsLastFailedHr{};
    CacheLineAtomicU64 execPrepTicks{};
    CacheLineAtomicU64 execLockWaitTicks{};
    CacheLineAtomicU64 execActiveStatusTicks{};
    CacheLineAtomicU64 execCollectTicks{};
    CacheLineAtomicU64 execNativeDriverTicks{};
    CacheLineAtomicU64 execRetireDestroyTicks{};
    CacheLineAtomicU64 execRetireHandoffTicks{};
    CacheLineAtomicU64 execSubmitResidualTicks{};
    CacheLineAtomicU64 execCrossQueueWaitTicks{};
    CacheLineAtomicU64 execSlotMemoryUploadTicks{};
    CacheLineAtomicU64 execUmaPrologueTicks{};
    CacheLineAtomicU64 execPostTrackingTicks{};
    CacheLineAtomicU64 execPostValueTicks{};
    CacheLineAtomicU64 execPostDescriptorTicks{};
    CacheLineAtomicU64 execPostCleanupTicks{};
    CacheLineAtomicU64 execSubmitFenceWaitTicks{};
    CacheLineAtomicU64 execNativeCalls{};
    CacheLineAtomicU64 nativeRecordingCreated{};
    CacheLineAtomicU64 nativeRecordingReused{};
    CacheLineAtomicU64 nativeRecordingFallback{};
    CacheLineAtomicU64 execSignalTicks{};
    CacheLineAtomicU64 execTimestampPublishTicks{};
    CacheLineAtomicU64 execDeferredCompletionTicks{};
    CacheLineAtomicU64 execKeepAliveObjectsTotal{};
};

inline PhaseProfileCounters& GetPhaseProfileCounters() noexcept
{
    static alignas(64) PhaseProfileCounters counters{};
    return counters;
}

inline void NoteUnconditionalWorkHeartbeat(UINT64 delta = 1ull) noexcept
{
    GetPhaseProfileCounters().unconditionalWorkHeartbeat.fetch_add(delta, std::memory_order_relaxed);
}

void RecordPresentTelemetry(UINT64 gbDraws, bool isScene3dActive,
                            double presMs = 0.0, double reclaimMs = 0.0) noexcept;
// Framewaits histograms (NEW-LARP2-01): cumulative per-millisecond counts since
// the last present, reported in the periodic telemetry file. All recorders are
// no-ops unless the phase profile switch is enabled.
void RecordFramewaitsPresent(UINT64 presentQpc) noexcept;
void RecordFramewaitsExecute() noexcept;
void RecordFramewaitsDraw() noexcept;
void RecordFramewaitsDispatch() noexcept;
void FlushInProcessTelemetryNow() noexcept;
void AppendExecSubphaseAndVramTelemetryLines(std::string& out, double msPerTick) noexcept;

inline UINT64 QueryPerfFreqCached() noexcept
{
    static const UINT64 freq = []() noexcept -> UINT64 {
        LARGE_INTEGER li{};
        return (QueryPerformanceFrequency(&li) && li.QuadPart > 0)
            ? static_cast<UINT64>(li.QuadPart)
            : 10000000ull;
    }();
    return freq;
}

class ScopedPhaseTimer {
public:
    ScopedPhaseTimer(std::atomic<UINT64>& tickCounter, std::atomic<UINT64>* callCounter = nullptr) noexcept
        : enabled_(Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE")),
          tickCounter_(&tickCounter),
          callCounter_(callCounter)
    {
        if (enabled_) {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            start_ = static_cast<UINT64>(now.QuadPart);
        }
    }

    ScopedPhaseTimer(CacheLineAtomicU64& tickCounter, CacheLineAtomicU64* callCounter = nullptr) noexcept
        : enabled_(Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE")),
          tickCounter_(&tickCounter.value),
          callCounter_(callCounter ? &callCounter->value : nullptr)
    {
        if (enabled_) {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            start_ = static_cast<UINT64>(now.QuadPart);
        }
    }

    template<size_t kStripes>
    ScopedPhaseTimer(StripedAtomicU64<kStripes>& tickCounter,
                     StripedAtomicU64<kStripes>* callCounter = nullptr) noexcept
        : enabled_(Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE"))
    {
        if (enabled_) {
            tickCounter_ = &tickCounter.LocalAtomic();
            callCounter_ = callCounter ? &callCounter->LocalAtomic() : nullptr;
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            start_ = static_cast<UINT64>(now.QuadPart);
        }
    }

    ~ScopedPhaseTimer() noexcept { Stop(); }

    void Stop() noexcept
    {
        if (enabled_) {
            enabled_ = false;
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            const UINT64 end = static_cast<UINT64>(now.QuadPart);
            if (end >= start_ && tickCounter_) {
                tickCounter_->fetch_add(end - start_, std::memory_order_relaxed);
            }
            if (callCounter_) {
                callCounter_->fetch_add(1ull, std::memory_order_relaxed);
            }
        }
    }

    ScopedPhaseTimer(const ScopedPhaseTimer&) = delete;
    ScopedPhaseTimer& operator=(const ScopedPhaseTimer&) = delete;

private:
    bool enabled_ = false;
    std::atomic<UINT64>* tickCounter_ = nullptr;
    std::atomic<UINT64>* callCounter_ = nullptr;
    UINT64 start_ = 0ull;
};

inline constexpr GUID kScarlettClearRestoreCommon = pc_compat::kScarlettClearRestoreCommonGuid;

using PFN_CREATE_DXGI_FACTORY_2 = HRESULT(WINAPI*)(UINT Flags, REFIID riid, void** ppFactory);
using PFN_CREATE_DXGI_FACTORY_1 = HRESULT(WINAPI*)(REFIID riid, void** ppFactory);

// Xbox Scarlett-only DXGI_FORMAT values (116..120) mapped to 32-bit/texel Desktop equivalents
// so allocation sizes, placed offsets, and Desktop D3D12 views stay valid with 0 Debug errors.
enum : UINT {
    kScarlettDxgiFormatR10G10B10_7E3_A2_FLOAT = 116u,
    kScarlettDxgiFormatR10G10B10_6E4_A2_FLOAT = 117u,
    kScarlettDxgiFormatD16_UNORM_S8_UINT = 118u,
    kScarlettDxgiFormatR16_UNORM_X8_TYPELESS = 119u,
    kScarlettDxgiFormatX16_TYPELESS_G8_UINT = 120u,
};

enum class ScarlettFormatUse {
    Resource,
    RenderTarget,
    DepthStencil,
    ShaderResource,
    UnorderedAccess,
};

template<class T>
UINT64 TraceArgValue(T value) noexcept
{
    if constexpr (std::is_pointer_v<T>) {
        return static_cast<UINT64>(reinterpret_cast<UINT_PTR>(value));
    } else {
        return static_cast<UINT64>(value);
    }
}

// ---------------------------------------------------------------------------
// Desktop Runtime Loading & Cross-TU Utilities
// ---------------------------------------------------------------------------

struct DesktopRuntime {
    HRESULT d3d12LoadStatus = E_FAIL;
    HRESULT dxgiLoadStatus = E_FAIL;
    PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serializeRootSignature = nullptr;
    PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER createRootSignatureDeserializer = nullptr;
    PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER createVersionedRootSignatureDeserializer = nullptr;
    PFN_D3D12_CREATE_DEVICE createDevice = nullptr;
    PFN_D3D12_GET_DEBUG_INTERFACE getDebugInterface = nullptr;
    PFN_CREATE_DXGI_FACTORY_2 createDxgiFactory2 = nullptr;
    PFN_CREATE_DXGI_FACTORY_1 createDxgiFactory1 = nullptr;

    HRESULT D3D12UnavailableStatus() const noexcept
    {
        return FAILED(d3d12LoadStatus) ? d3d12LoadStatus : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    }
};

const DesktopRuntime& Runtime() noexcept;

DXGI_FORMAT ResolveFeatureQueryFormat(DXGI_FORMAT format, bool forDepthStencil, bool forUav) noexcept;
DXGI_FORMAT TranslateScarlettFormatToDesktop(DXGI_FORMAT format, ScarlettFormatUse use) noexcept;
void MarkScarlettClearResource(IUnknown* object);
bool IsWritableCompletionQword(UINT64 resolvedAddress) noexcept;

struct WritableCompletionRegionCacheEntry {
    UINT64 regionBase = 0ull;
    UINT64 regionEnd = 0ull;
    SIZE_T regionSize = 0u;
    uint32_t hitsRemaining = 0u;
    uint64_t cacheEpoch = 0ull;
    uint64_t mappingGen = 0ull;
    uint64_t roFaultSeq = 0ull;
};

inline constexpr size_t kWritableCompletionCacheSize = 256u;
inline constexpr uint32_t kWritableCompletionCacheMaxHits = 4096u;

inline std::atomic<uint64_t>& WritableCompletionCacheGlobalEpoch() noexcept
{
    static std::atomic<uint64_t> s_epoch{1ull};
    return s_epoch;
}

inline void BumpWritableCompletionCacheGlobalEpoch() noexcept
{
    WritableCompletionCacheGlobalEpoch().fetch_add(1ull, std::memory_order_acq_rel);
}

inline WritableCompletionRegionCacheEntry* ThreadWritableCompletionCache(
    bool createIfMissing = true) noexcept
{
    thread_local std::unique_ptr<WritableCompletionRegionCacheEntry[]> s_cache;
    if (!s_cache && createIfMissing) [[unlikely]] {
        s_cache.reset(new (std::nothrow) WritableCompletionRegionCacheEntry[kWritableCompletionCacheSize]{});
    }
    return s_cache.get();
}

inline size_t WritableCompletionCacheIndex(UINT64 addr) noexcept
{
    return static_cast<size_t>((addr >> 16u) & (kWritableCompletionCacheSize - 1u));
}

inline void InvalidateWritableCompletionCache(UINT64 resolvedAddress) noexcept
{
    auto* cache = ThreadWritableCompletionCache(/*createIfMissing=*/false);
    if (!cache) {
        return;
    }
    WritableCompletionRegionCacheEntry& entry = cache[WritableCompletionCacheIndex(resolvedAddress)];
    entry.regionBase = 0ull;
    entry.regionEnd = 0ull;
    entry.regionSize = 0u;
    entry.hitsRemaining = 0u;
    entry.cacheEpoch = 0ull;
    entry.mappingGen = 0ull;
    entry.roFaultSeq = 0ull;
}

// Lock-free fast-path validator for completion QWORD writes:
//   Tier 1: xmem.dll O(1) placeholder pool bitmap via XMemCompatQueryUmaRange (zero VirtualQuery).
//   Tier 2: Thread-local 256-slot direct-mapped writable-region cache invalidated by global
//           remap/VirtualProtect epoch, XMem mapping generation, and RO-guard fault sequence.
//   Tier 3: VirtualQuery slow-path only on first-seen/evicted/invalidated non-placeholder pages.
inline bool FastQueryWritableCompletionQword(
    UINT64 resolvedAddress,
    SIZE_T* outRegionSize = nullptr,
    bool* outIsXmemUma = nullptr) noexcept
{
    if (outRegionSize) {
        *outRegionSize = 0u;
    }
    if (outIsXmemUma) {
        *outIsXmemUma = false;
    }
    if (resolvedAddress == 0ull || (resolvedAddress % sizeof(UINT64)) != 0ull) {
        return false;
    }
    const UINT64 maxAddr = static_cast<UINT64>((std::numeric_limits<UINT_PTR>::max)());
    if (resolvedAddress > maxAddr - (sizeof(UINT64) - 1ull)) {
        return false;
    }

    const auto xmemApi = pc_compat::uma_upload_detail::ResolveXMemUmaApi();
    if (xmemApi.queryUmaRange) {
        UINT64 cpuVa = resolvedAddress;
        const DWORD xmemState = xmemApi.queryUmaRange(resolvedAddress, sizeof(UINT64), &cpuVa);
        if (xmemState == MEM_COMMIT) {
            if (outIsXmemUma) {
                *outIsXmemUma = true;
            }
            if (outRegionSize) {
                *outRegionSize = (std::numeric_limits<SIZE_T>::max)();
            }
            return true;
        }
        if (xmemState == MEM_RESERVE) {
            if (outIsXmemUma) {
                *outIsXmemUma = true;
            }
            return false;
        }
    }

    const uint64_t curEpoch = WritableCompletionCacheGlobalEpoch().load(std::memory_order_acquire);
    const uint64_t curMapGen = pc_compat::mapped_identity::MappingGeneration();
    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    const uint64_t curRoSeq = roGuard.CurrentFaultLogSeq();
    const bool pageRoArmed = roGuard.QueryPageState(resolvedAddress & ~65535ull).armed;

    auto* cache = ThreadWritableCompletionCache();
    WritableCompletionRegionCacheEntry* const entry =
        cache ? &cache[WritableCompletionCacheIndex(resolvedAddress)] : nullptr;
    // Prove containment before subtracting the address from the cached end.
    if (entry &&
        !pageRoArmed &&
        entry->hitsRemaining > 0u &&
        entry->cacheEpoch == curEpoch &&
        entry->mappingGen == curMapGen &&
        entry->roFaultSeq == curRoSeq &&
        resolvedAddress >= entry->regionBase &&
        resolvedAddress < entry->regionEnd &&
        (entry->regionEnd - resolvedAddress) >= sizeof(UINT64)) {
        --entry->hitsRemaining;
        if (outRegionSize) {
            *outRegionSize = entry->regionSize;
        }
        return true;
    }

    MEMORY_BASIC_INFORMATION region{};
    if (!VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(resolvedAddress)),
                      &region, sizeof(region))) {
        if (entry && resolvedAddress >= entry->regionBase && resolvedAddress < entry->regionEnd) {
            InvalidateWritableCompletionCache(resolvedAddress);
        }
        return false;
    }
    if (region.State != MEM_COMMIT || (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
        if (pageRoArmed) {
            roGuard.DisarmRange(resolvedAddress & ~65535ull, 65536ull);
        }
        if (entry && resolvedAddress >= entry->regionBase && resolvedAddress < entry->regionEnd) {
            InvalidateWritableCompletionCache(resolvedAddress);
        }
        return false;
    }
    const DWORD baseProtect = region.Protect & 0xFFu;
    bool roGuarded = false;
    if (baseProtect != PAGE_READWRITE && baseProtect != PAGE_EXECUTE_READWRITE) {
        const DWORD allocProtect = region.AllocationProtect & 0xFFu;
        const bool readableNow =
            (baseProtect == PAGE_READONLY || baseProtect == PAGE_EXECUTE_READ);
        const bool writableAlloc =
            (allocProtect == PAGE_READWRITE || allocProtect == PAGE_EXECUTE_READWRITE);
        if (readableNow && writableAlloc && pageRoArmed) {
            roGuarded = true;
        } else {
            if (entry && resolvedAddress >= entry->regionBase && resolvedAddress < entry->regionEnd) {
                InvalidateWritableCompletionCache(resolvedAddress);
            }
            return false;
        }
    } else if (pageRoArmed) {
        // External VirtualProtect flipped an armed RO-guard page back to writable;
        // disarm the stale guard state so readback/write-watch coherency stays sound.
        roGuard.DisarmRange(resolvedAddress & ~65535ull, 65536ull);
        BumpWritableCompletionCacheGlobalEpoch();
        GetSubmissionSoundnessCounters().roGuardExternalProtectReconciled.fetch_add(
            1ull, std::memory_order_relaxed);
    }
    const UINT64 segBase = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(region.BaseAddress));
    const UINT64 segEnd = segBase + region.RegionSize;
    const bool ok =
        segEnd >= segBase && resolvedAddress >= segBase && (segEnd - resolvedAddress) >= sizeof(UINT64);
    if (!ok) {
        return false;
    }
    if (entry && !roGuarded) {
        entry->regionBase = segBase;
        entry->regionEnd = segEnd;
        entry->regionSize = region.RegionSize;
        entry->hitsRemaining = kWritableCompletionCacheMaxHits;
        entry->cacheEpoch = WritableCompletionCacheGlobalEpoch().load(std::memory_order_acquire);
        entry->mappingGen = curMapGen;
        entry->roFaultSeq = roGuard.CurrentFaultLogSeq();
    }
    if (outRegionSize) {
        *outRegionSize = region.RegionSize;
    }
    return true;
}

// ---------------------------------------------------------------------------
// COM Proxy Wrapper for Xbox-Specific Device IIDs
// ---------------------------------------------------------------------------

class XboxDeviceProxy final : public ID3D12XboxDeviceCompat {
public:
    XboxDeviceProxy(
        ComPtr<ID3D12Device> desktopDevice,
        const D3D12XBOX_CREATE_DEVICE_PARAMETERS& createParams,
        const D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS& vmParams,
        D3D_FEATURE_LEVEL negotiatedLevel,
        bool isWarpFallback) noexcept;

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // ID3D12Object
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* pDataSize, void* pData) override;
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize, const void* pData) override;
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* pData) override;
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR Name) override;

    // ID3D12Device
    UINT STDMETHODCALLTYPE GetNodeCount() override;
    HRESULT STDMETHODCALLTYPE CreateCommandQueue(
        const D3D12_COMMAND_QUEUE_DESC* pDesc,
        REFIID riid,
        void** ppCommandQueue) override;
    HRESULT STDMETHODCALLTYPE CreateCommandAllocator(
        D3D12_COMMAND_LIST_TYPE type,
        REFIID riid,
        void** ppCommandAllocator) override;
    HRESULT STDMETHODCALLTYPE CreateGraphicsPipelineState(
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pDesc,
        REFIID riid,
        void** ppPipelineState) override;
    HRESULT STDMETHODCALLTYPE CreateComputePipelineState(
        const D3D12_COMPUTE_PIPELINE_STATE_DESC* pDesc,
        REFIID riid,
        void** ppPipelineState) override;
    HRESULT STDMETHODCALLTYPE CreateCommandList(
        UINT nodeMask,
        D3D12_COMMAND_LIST_TYPE type,
        ID3D12CommandAllocator* pCommandAllocator,
        ID3D12PipelineState* pInitialState,
        REFIID riid,
        void** ppCommandList) override;
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(
        D3D12_FEATURE Feature,
        void* pFeatureSupportData,
        UINT FeatureSupportDataSize) override;
    HRESULT STDMETHODCALLTYPE CreateDescriptorHeap(
        const D3D12_DESCRIPTOR_HEAP_DESC* pDescriptorHeapDesc,
        REFIID riid,
        void** ppvHeap) override;
    UINT STDMETHODCALLTYPE GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapType) override;
    HRESULT STDMETHODCALLTYPE CreateRootSignature(
        UINT nodeMask,
        const void* pBlobWithRootSignature,
        SIZE_T blobLengthInBytes,
        REFIID riid,
        void** ppvRootSignature) override;
    void STDMETHODCALLTYPE CreateConstantBufferView(
        const D3D12_CONSTANT_BUFFER_VIEW_DESC* pDesc,
        D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override;
    void STDMETHODCALLTYPE CreateShaderResourceView(
        ID3D12Resource* pResource,
        const D3D12_SHADER_RESOURCE_VIEW_DESC* pDesc,
        D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override;
    void STDMETHODCALLTYPE CreateUnorderedAccessView(
        ID3D12Resource* pResource,
        ID3D12Resource* pCounterResource,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* pDesc,
        D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override;
    void STDMETHODCALLTYPE CreateRenderTargetView(
        ID3D12Resource* pResource,
        const D3D12_RENDER_TARGET_VIEW_DESC* pDesc,
        D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override;
    void STDMETHODCALLTYPE CreateDepthStencilView(
        ID3D12Resource* pResource,
        const D3D12_DEPTH_STENCIL_VIEW_DESC* pDesc,
        D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override;
    void STDMETHODCALLTYPE CreateSampler(
        const D3D12_SAMPLER_DESC* pDesc,
        D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override;
    void STDMETHODCALLTYPE CopyDescriptors(
        UINT NumDestDescriptorRanges,
        const D3D12_CPU_DESCRIPTOR_HANDLE* pDestDescriptorRangeStarts,
        const UINT* pDestDescriptorRangeSizes,
        UINT NumSrcDescriptorRanges,
        const D3D12_CPU_DESCRIPTOR_HANDLE* pSrcDescriptorRangeStarts,
        const UINT* pSrcDescriptorRangeSizes,
        D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapsType) override;
    void STDMETHODCALLTYPE CopyDescriptorsSimple(
        UINT NumDescriptors,
        D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptorRangeStart,
        D3D12_CPU_DESCRIPTOR_HANDLE SrcDescriptorRangeStart,
        D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapsType) override;
    D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE GetResourceAllocationInfo(
        UINT visibleMask,
        UINT numResourceDescs,
        const D3D12_RESOURCE_DESC* pResourceDescs) override;
    D3D12_HEAP_PROPERTIES STDMETHODCALLTYPE GetCustomHeapProperties(
        UINT nodeMask,
        D3D12_HEAP_TYPE heapType) override;
    HRESULT STDMETHODCALLTYPE CreateCommittedResource(
        const D3D12_HEAP_PROPERTIES* pHeapProperties,
        D3D12_HEAP_FLAGS HeapFlags,
        const D3D12_RESOURCE_DESC* pDesc,
        D3D12_RESOURCE_STATES InitialResourceState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
        REFIID riidResource,
        void** ppvResource) override;
    HRESULT STDMETHODCALLTYPE CreateHeap(
        const D3D12_HEAP_DESC* pDesc,
        REFIID riid,
        void** ppvHeap) override;
    HRESULT STDMETHODCALLTYPE CreatePlacedResource(
        ID3D12Heap* pHeap,
        UINT64 HeapOffset,
        const D3D12_RESOURCE_DESC* pDesc,
        D3D12_RESOURCE_STATES InitialState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
        REFIID riid,
        void** ppvResource) override;
    HRESULT STDMETHODCALLTYPE CreateReservedResource(
        const D3D12_RESOURCE_DESC* pDesc,
        D3D12_RESOURCE_STATES InitialState,
        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
        REFIID riid,
        void** ppvResource) override;
    HRESULT STDMETHODCALLTYPE CreateSharedHandle(
        ID3D12DeviceChild* pObject,
        const SECURITY_ATTRIBUTES* pAttributes,
        DWORD Access,
        LPCWSTR Name,
        HANDLE* pHandle) override;
    HRESULT STDMETHODCALLTYPE OpenSharedHandle(
        HANDLE NTHandle,
        REFIID riid,
        void** ppvObj) override;
    HRESULT STDMETHODCALLTYPE OpenSharedHandleByName(
        LPCWSTR Name,
        DWORD Access,
        HANDLE* pNTHandle) override;
    HRESULT STDMETHODCALLTYPE MakeResident(
        UINT NumObjects,
        ID3D12Pageable* const* ppObjects) override;
    HRESULT STDMETHODCALLTYPE Evict(
        UINT NumObjects,
        ID3D12Pageable* const* ppObjects) override;
    HRESULT STDMETHODCALLTYPE CreateFence(
        UINT64 InitialValue,
        D3D12_FENCE_FLAGS Flags,
        REFIID riid,
        void** ppFence) override;
    HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override;
    void STDMETHODCALLTYPE GetCopyableFootprints(
        const D3D12_RESOURCE_DESC* pResourceDesc,
        UINT FirstSubresource,
        UINT NumSubresources,
        UINT64 BaseOffset,
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT* pLayouts,
        UINT* pNumRows,
        UINT64* pRowSizeInBytes,
        UINT64* pTotalBytes) override;
    HRESULT STDMETHODCALLTYPE CreateQueryHeap(
        const D3D12_QUERY_HEAP_DESC* pDesc,
        REFIID riid,
        void** ppvHeap) override;
    HRESULT STDMETHODCALLTYPE SetStablePowerState(BOOL Enable) override;
    HRESULT STDMETHODCALLTYPE CreateCommandSignature(
        const D3D12_COMMAND_SIGNATURE_DESC* pDesc,
        ID3D12RootSignature* pRootSignature,
        REFIID riid,
        void** ppvCommandSignature) override;
    void STDMETHODCALLTYPE GetResourceTiling(
        ID3D12Resource* pTiledResource,
        UINT* pNumTilesForEntireResource,
        D3D12_PACKED_MIP_INFO* pPackedMipDesc,
        D3D12_TILE_SHAPE* pStandardTileShapeForNonPackedMips,
        UINT* pNumSubresourceTilings,
        UINT FirstSubresourceTilingToGet,
        D3D12_SUBRESOURCE_TILING* pSubresourceTilingsForNonPackedMips) override;
    LUID STDMETHODCALLTYPE GetAdapterLuid() override;

    // ID3D12XboxDeviceCompat
    HRESULT STDMETHODCALLTYPE GetCreateParameters(
        D3D12XBOX_CREATE_DEVICE_PARAMETERS* pOutParams) override;
    HRESULT STDMETHODCALLTYPE GetVirtualMemoryParameters(
        D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS* pOutParams) override;
    BOOL STDMETHODCALLTYPE IsWarpFallback() override;
    D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetNegotiatedFeatureLevel() override;
    HRESULT STDMETHODCALLTYPE ValidateXboxDxgiFormat(
        DXGI_FORMAT format,
        D3D12XBOX_DXGI_FORMAT_INFO* pOutInfo) override;
    HRESULT STDMETHODCALLTYPE GetDesktopDevice(REFIID riid, void** ppvDevice) override;

private:
    ~XboxDeviceProxy() = default;

    std::atomic<ULONG> refCount_;
    ComPtr<ID3D12Device> realDevice_;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS createParams_;
    D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS vmParams_;
    D3D_FEATURE_LEVEL negotiatedLevel_;
    bool isWarpFallback_;
};

// ---------------------------------------------------------------------------
// Forward Declarations for Scarlett ABI Wrappers & Shared State
// ---------------------------------------------------------------------------

struct ActivePassSharedState;
struct ScarlettCommandQueue;
struct ScarlettCommandList;
struct ScarlettDescriptorHeap;
struct ScarlettDevice;

// Re-applies any title-configured VRS shading rate after an internal blit
// resets it to 1x1 on a DIRECT command list.
void RestoreShadingRateAfterInternalBlit(ScarlettCommandList* list) noexcept;

// Defined in translated_gfx.cpp; clears the current thread's graphics
// root-VA stable cache so its strong references do not outlive list Reset.
void ClearCurrentThreadGraphicsRootVaStableCache() noexcept;

// Defined in translated_gfx.cpp; advances the stable-cache generation so
// every thread's cache drops its strong references at its next lookup or
// store. Called when a device is finally released.
void BumpGraphicsRootVaStableCacheGeneration() noexcept;

// Bounded, differential GPU-to-CPU publication for known slot-memory UAVs.
// SIZE_MAX means that no safe backing was resolved or readback was unavailable.
size_t BeginSmallSlotMemoryReadback(ScarlettCommandList* list, UINT64 titleAddress) noexcept;
void FinishSmallSlotMemoryReadback(ScarlettCommandList* list, size_t index) noexcept;

// Selective compute-UAV GPU->CPU readback (deduplicated per command list with
// submission-time epilogue snapshot) remains bounded for coherent/non-WC and WC
// buffers. GPU-to-GPU cross-alias propagation has no source size cutoff.
struct ComputeBufferAliasWriter {
    ID3D12Resource* resource = nullptr;
    // Scope of possible shader writes in resource-relative bytes.
    UINT64 begin = 0ull;
    UINT64 end = UINT64_MAX;
    // A writable shadow contributes to the original resource after copy-back.
    const ID3D12Resource* shadow = nullptr;
};
void PrepareSelectiveComputeUavReadbacks(
    ScarlettCommandList* list, std::span<const ComputeBufferAliasWriter> writers,
    std::span<ID3D12Resource* const> uavResources,
    UINT64 shaderHashPrefix = 0ull) noexcept;
inline constexpr size_t kSelectiveUavReadbackProfileTextCapacity = 4096u;
// Returns snprintf's character count (excluding NUL), or a negative error.
// The buffer is empty on failure or truncation; reject counts >= capacity.
int FormatSelectiveUavReadbackProfile(char* outBuf, size_t outBufBytes, double msPerTick) noexcept;
struct ComputeBufferAliasCopy {
    ID3D12Resource* source = nullptr;
    ComPtr<ID3D12Resource> destination;
    UINT64 srcOffset = 0ull;
    UINT64 dstOffset = 0ull;
    UINT64 bytes = 0ull;
};
struct ComputeBufferAliasFailure {
    const char* reason = nullptr;
    ComputeBufferAliasWriter writer{};
    ComputeBufferAliasWriter peer{};
};
HRESULT PrepareComputeUavCrossAliasCopies(
    ScarlettCommandList* list, std::span<const ComputeBufferAliasWriter> writers,
    std::vector<ComputeBufferAliasCopy>& copies, ComputeBufferAliasFailure* failure = nullptr) noexcept;
void LogComputeBufferAliasFailure(
    const ScarlettCommandList& list, HRESULT hr, const ComputeBufferAliasFailure& failure,
    const std::array<unsigned char, 16>& shaderHash, size_t writerCount,
    bool opaque, bool unscanned, bool unresolved, const char* coverageDetails = "") noexcept;
void PropagateSelectiveComputeUavCrossAliases(
    ScarlettCommandList* list, std::span<const ComputeBufferAliasCopy> copies) noexcept;

namespace cmdlist3d {
void AppendUmaMaterialTelemetryFields(std::string& out) noexcept;
} // namespace cmdlist3d

struct CommandSignatureMeta {
    struct ConstantArg {
        UINT byteOffset = 0u;
        UINT rootParameterIndex = 0u;
        UINT destOffsetIn32BitValues = 0u;
        UINT num32BitValuesToSet = 0u;
    };
    static constexpr UINT kMaxConstantArgs = 8u;

    UINT primaryArgumentType = UINT_MAX;
    UINT primaryArgumentByteOffset = 0u;
    UINT staticDispatchFlags = 0u;
    UINT byteStride = 0u;
    UINT numArguments = 0u;
    bool hasDrawIndexed = false;
    UINT drawIndexedByteOffset = 0u;
    bool isDrawInstanced = false;
    bool isDispatch = false;
    bool isDispatchMesh = false;
    bool isXboxExtendedDispatch = false;
    bool hasRootArgs = false;
    bool hasUnsupportedRootArgs = false;
    bool hasLeadingPadding = false;
    UINT constantArgCount = 0u;
    std::array<ConstantArg, kMaxConstantArgs> constantArgs{};
};
HRESULT RegisterCommandSignatureMeta(
    const void* cmdSigPtr,
    const D3D12_COMMAND_SIGNATURE_DESC& desc) noexcept;
bool LookupCommandSignatureMeta(
    UINT64 cmdSigPtrValue,
    CommandSignatureMeta& outMeta) noexcept;

// ---------------------------------------------------------------------------
// 1. ScarlettCommandQueue
// ---------------------------------------------------------------------------

struct ScarlettCommandQueue {
    const FARPROC* vtable;
    // GDKX 261000 ID3D12CommandQueue inline header layout:
    //   +0x00 m_pFunction (vtable)
    //   +0x08 IGraphicsUnknown flags (4B)
    //   +0x0C IGraphicsUnknown m_RefCount (4B)
    //   +0x10 ID3D12CommandQueue::m_Type (D3D12_COMMAND_LIST_TYPE, 4B)
    ULONG gdkxHeaderFlags{0u};
    std::atomic<ULONG> refs{1u};
    D3D12_COMMAND_LIST_TYPE gdkxQueueType{D3D12_COMMAND_LIST_TYPE_DIRECT};
    ComPtr<ID3D12CommandQueue> desktop;
    std::shared_ptr<ActivePassSharedState> activePassShared;
    ComPtr<IUnknown> guestDevice{};
    pc_compat::ScarlettPresenter presenter{};
    pc_compat::ScarlettCommandSubmission submission{
        desktop.Get(), true};
    ComPtr<IDXGIFactory2> cachedDxgiFactory{};
    std::weak_ptr<pc_compat::ScarlettVramBudget> vramBudget{};
    std::weak_ptr<pc_compat::ScarlettSrvBackingResolver> srvBacking{};
    std::weak_ptr<pc_compat::ScarlettDescriptorBridge> descriptors{};
    // A failed internal dependency cannot be skipped: later signals would
    // otherwise advertise completion of work that was never executed.
    std::atomic<HRESULT> dependencyFailure{S_OK};
    // Per-queue publication ordering; unrelated queues never share a lock stripe.
    mutable std::mutex publicationSubmitMutex;
    std::shared_ptr<pc_compat::ScarlettFrameTiming> frameTiming;
    D3D12_COMMAND_QUEUE_FLAGS gdkxQueueFlags{D3D12_COMMAND_QUEUE_FLAG_NONE};

    static HRESULT STDMETHODCALLTYPE QueryInterface(ScarlettCommandQueue* self, REFIID iid, void** out);
    static ULONG STDMETHODCALLTYPE AddRef(ScarlettCommandQueue* self);
    static ULONG STDMETHODCALLTYPE Release(ScarlettCommandQueue* self);
    static HRESULT STDMETHODCALLTYPE GetPrivateData(ScarlettCommandQueue* self, REFGUID guid, UINT* pDataSize, void* pData);
    static HRESULT STDMETHODCALLTYPE SetPrivateData(ScarlettCommandQueue* self, REFGUID guid, UINT dataSize, const void* pData);
    static HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(ScarlettCommandQueue* self, REFGUID guid, const IUnknown* pData);
    static HRESULT STDMETHODCALLTYPE SetName(ScarlettCommandQueue* self, LPCWSTR name);
    static HRESULT STDMETHODCALLTYPE GetTimestampFrequency(ScarlettCommandQueue* self, UINT64* frequency);
    static HRESULT STDMETHODCALLTYPE Signal(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value);
    static HRESULT STDMETHODCALLTYPE Wait(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value);
    static HRESULT STDMETHODCALLTYPE PresentX(ScarlettCommandQueue* self, UINT count,
                                               const pc_compat::ScarlettPresentPlane* planes, const void* presentParams);
    static HRESULT STDMETHODCALLTYPE SuspendX(ScarlettCommandQueue* self, UINT flags);
    static HRESULT STDMETHODCALLTYPE ResumeX(ScarlettCommandQueue* self);
    static void STDMETHODCALLTYPE ExecuteCommandListsX(ScarlettCommandQueue* self, UINT count,
                                                        void* const* lists, UINT64 frameToken, UINT flags);
    static HRESULT STDMETHODCALLTYPE CopyPageMappingsX(
        ScarlettCommandQueue* self, UINT64 destination, UINT count, const void* ranges,
        UINT64 gpuBase, UINT pageCount, UINT flags);
    static HRESULT STDMETHODCALLTYPE ClearPageMappingsX(
        ScarlettCommandQueue* self, UINT64 destination, UINT pageCount, UINT flags);
    static HRESULT STDMETHODCALLTYPE CopyPageMappingsBatchX(
        ScarlettCommandQueue* self, UINT count, const void* ranges, UINT64 gpuBase, UINT pageCount, UINT flags);

};

static_assert(std::is_standard_layout_v<ScarlettCommandQueue>);
const FARPROC* GetScarlettCommandQueueVTable() noexcept;

// ---------------------------------------------------------------------------
// 3. CachedDeviceFeatures
// ---------------------------------------------------------------------------

struct CachedDeviceFeatures {
    bool initialized = false;
    bool depthBoundsSupported = false;
    bool isUma = false;
    bool isCacheCoherentUma = false;
    bool gpuUploadHeapSupported = false;
    UINT64 dedicatedVideoMemoryBytes = 0;
    UINT64 sharedSystemMemoryBytes = 0;
    ComPtr<IDXGIAdapter3> adapter3;
    D3D12_VARIABLE_SHADING_RATE_TIER vrsTier = D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED;
    bool vrsAdditionalShadingRates = false;
    bool vrsSumCombinerSupported = false;

    static CachedDeviceFeatures Query(ID3D12Device* device) noexcept;
};

// ---------------------------------------------------------------------------
// 4. ActivePassSharedState
// ---------------------------------------------------------------------------

struct ActivePassSharedState {
    mutable std::mutex mutex;
    ComPtr<ID3D12Resource> lastHdrSceneRt;
    DXGI_FORMAT lastHdrSceneFormat = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource> lastGBufferRt0;
    DXGI_FORMAT lastGBufferFmt0 = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource> lastGBufferRt1;
    DXGI_FORMAT lastGBufferFmt1 = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource> lastGBufferRt2;
    DXGI_FORMAT lastGBufferFmt2 = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource> lastGBufferDsv;
    DXGI_FORMAT lastGBufferDsvFmt = DXGI_FORMAT_UNKNOWN;
    UINT lastGBufferNumRts = 0;
    std::atomic<uint32_t> scene3dFramesPresented{0};
    std::atomic<UINT64> frameCounter{0u};
    std::atomic<uint64_t> frameIndex{0u};
    std::atomic<uint64_t> translatedDrawsThisFrame{0u};
    std::atomic<uint64_t> translatedMeshDrawsThisFrame{0u};
    std::atomic<uint64_t> translated3dDrawsThisFrame{0u};

    [[nodiscard]] pc_compat::ScarlettCaptureFrame NextCaptureFrame() const noexcept
    {
        return {scene3dFramesPresented.load(std::memory_order_relaxed) + 1u,
                frameIndex.load(std::memory_order_relaxed) + 1ull};
    }

    ~ActivePassSharedState() noexcept;
    void InvalidateUmaTextureRange(UINT64 startVa, UINT64 endVa) noexcept;
    void ResetFrameCounters() noexcept;
    void RecordHdrSceneTarget(ID3D12Resource* resource, DXGI_FORMAT format) noexcept;
    ComPtr<ID3D12Resource> SnapshotHdrSceneTarget(DXGI_FORMAT* outFormat = nullptr) noexcept;
    void RecordExternalUpscaleOutput(
        ID3D12Resource* colorIn,
        ID3D12Resource* outputOut,
        DXGI_FORMAT outputFmt,
        UINT outW,
        UINT outH) noexcept;
    void RecordGBufferTargets(ID3D12Resource* rt0, DXGI_FORMAT fmt0,
                              ID3D12Resource* rt1, DXGI_FORMAT fmt1,
                              ID3D12Resource* rt2, DXGI_FORMAT fmt2,
                              ID3D12Resource* dsv, DXGI_FORMAT dsvFmt,
                              UINT numRts = 6u) noexcept;
    void SnapshotGBufferTargets(ComPtr<ID3D12Resource>& rt0, DXGI_FORMAT& fmt0,
                                ComPtr<ID3D12Resource>& rt1, DXGI_FORMAT& fmt1,
                                ComPtr<ID3D12Resource>& rt2, DXGI_FORMAT& fmt2,
                                ComPtr<ID3D12Resource>& dsv, DXGI_FORMAT& dsvFmt) noexcept;
    void Clear() noexcept;

    void PurgeResource(const ID3D12Resource* res) noexcept
    {
        if (!res) {
            return;
        }
        // Release matched COM references after unlocking mutex to avoid re-entrant destruction.
        std::array<ComPtr<ID3D12Resource>, 5> toRelease;
        size_t releaseCount = 0u;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto clearIfMatch = [&](ComPtr<ID3D12Resource>& slot, DXGI_FORMAT& fmt) noexcept {
                if (slot.Get() == res) {
                    toRelease[releaseCount++] = std::move(slot);
                    fmt = DXGI_FORMAT_UNKNOWN;
                }
            };
            clearIfMatch(lastHdrSceneRt, lastHdrSceneFormat);
            clearIfMatch(lastGBufferRt0, lastGBufferFmt0);
            clearIfMatch(lastGBufferRt1, lastGBufferFmt1);
            clearIfMatch(lastGBufferRt2, lastGBufferFmt2);
            clearIfMatch(lastGBufferDsv, lastGBufferDsvFmt);
        }
    }
};

// ---------------------------------------------------------------------------
// 5. ScarlettCommandList
// ---------------------------------------------------------------------------

enum class TranslatedGraphicsOperation : uint8_t { DrawIndexed, DrawInstanced, DispatchMesh };

struct TranslatedGraphicsCommand {
    TranslatedGraphicsOperation operation;
    UINT x;
    UINT y;
    UINT z;
    INT baseVertex = 0;
    UINT startInstance = 0;
    void* caller = nullptr;
};

struct TranslatedGraphicsReadyState {
    UINT rawViewsBase = 0;
    D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    UINT firstVertexBufferSlot = 0;
    std::span<const D3D12_VERTEX_BUFFER_VIEW> vertexBuffers;
    D3D12_INDEX_BUFFER_VIEW indexBuffer{};
    ID3D12Resource* strideBuffer = nullptr;
};

struct ScarlettCommandList {
    pc_compat::ScarlettCommandStream stream;
    ComPtr<IUnknown> guestDevice;
    ComPtr<ID3D12GraphicsCommandList> desktop;
    CommandListTextureStates textureStates;
    void RestoreTextureStates() noexcept;
    // The recorder retains the resources for the lifetime of the native recording.
    void EnqueuePostDispatchUavBarriers(
        std::span<ID3D12Resource* const> resources, bool needsGlobal, bool defer = true) noexcept;
    // The active native object and its last GPU execution are independent of
    // the logical recording number. Keep at most one alternate native object.
    std::mutex translatedSubmitMutex;
    ComPtr<ID3D12Fence> translatedSubmitFence;
    UINT64 translatedSubmitValue = 0;
    UINT64 submittedRecordingGeneration = 0;
    struct NativeRecordingSpare {
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12Fence> fence;
        UINT64 value = 0;
        bool everUnwrapped = false;
    } nativeSpare;
    UINT nativeNodeMask = 0;
    D3D12_COMMAND_LIST_TYPE titleListType = D3D12_COMMAND_LIST_TYPE_DIRECT;
    bool externalNativeUnwrapActive = false;    // external native pass currently holds unwrapped desktop list
    bool externalNativeUsedInRecording = false; // current native segment recorded external native commands
    bool desktopEverUnwrapped = false;          // current desktop COM object was exposed externally; never pool-recycle

    // Closed prefixes of a logical recording, submitted in command order.
    // Only the parent owns the prefixes; scheduler packets retain the parent
    // while referencing any prefix, so Reset cannot discard a pending segment.
    std::vector<ComPtr<IUnknown>> recordingPrefixes;
    ScarlettCommandList* recordingOwner = nullptr;
    std::vector<ComPtr<IUnknown>> segmentObjects;
    std::vector<std::shared_ptr<XMemCompatPhysicalLayoutLease>> recordedJoinedLayouts;

    // The GPU completion fence does not cover CPU publication of readbacks.
    ComPtr<ID3D12Fence> translatedReadbackFence;
    UINT64 translatedReadbackValue = 0;
    ComPtr<ID3D12CommandAllocator> allocator;
    pc_compat::ScarlettGpuSharedMemory frameWrites;
    std::vector<ComPtr<ID3D12Resource>> frameMarkerUploads;
    std::vector<pc_compat::DeferredCompletionWrite> deferredCompletionWrites;
    // CPU scratch may be sampled by a later submission prologue. Keep it
    // alive through all segments and GPU retirement, not just wrapper Reset.
    class ScratchArenaLifetime final : public IUnknown {
    public:
        explicit ScratchArenaLifetime(void* base) noexcept : base_(base) {}
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
            if (!out) return E_POINTER;
            *out = nullptr;
            if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1, std::memory_order_relaxed) + 1; }
        ULONG STDMETHODCALLTYPE Release() override {
            const ULONG remaining = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (!remaining) delete this;
            return remaining;
        }
    private:
        ~ScratchArenaLifetime() { VirtualFree(base_, 0, MEM_RELEASE); }
        void* base_;
        std::atomic<ULONG> refs_{1};
    };
    struct ScratchArenaBlock {
        void* base = nullptr;
        SIZE_T capacity = 0;
        SIZE_T cursor = 0;
        ComPtr<IUnknown> lifetime;
    };
    std::vector<ScratchArenaBlock> scratchArenaBlocks;
    std::vector<ComPtr<ID3D12Resource>> transferResources;
    UINT64 transferResourcesGeneration = 1ull;
    // Pointer-to-first-index map for large recordings. Built lazily at
    // kTransferResourceHashThreshold and kept in sync by owner mutations;
    // SyncTransferResourceIndex() reconciles out-of-band vector& mutations
    // (such as RecordTextureUpload, UmaBufferRefreshContext, or native_transfer)
    // before lookups so uniqueness and rollback remain exact.
    std::unordered_map<const ID3D12Resource*, UINT> transferResourceIndex;
    bool transferResourceIndexActive = false;
    std::size_t transferResourceIndexedSize = 0u;
    const ID3D12Resource* transferResourceIndexedTail = nullptr;

    void ClearTransferResourceIndex() noexcept
    {
        if (transferResourceIndex.bucket_count() > 512u) {
            decltype(transferResourceIndex){}.swap(transferResourceIndex);
        } else {
            transferResourceIndex.clear();
        }
        transferResourceIndexActive = false;
        transferResourceIndexedSize = 0u;
        transferResourceIndexedTail = nullptr;
    }

    bool RebuildTransferResourceIndex() noexcept
    {
        try {
            transferResourceIndex.clear();
            transferResourceIndex.reserve(transferResources.size());
            for (std::size_t i = 0u; i < transferResources.size(); ++i) {
                if (i >= UINT_MAX) {
                    ClearTransferResourceIndex();
                    return false;
                }
                const auto* const resPtr = transferResources[i].Get();
                if (resPtr &&
                    transferResourceIndex.find(resPtr) == transferResourceIndex.end()) {
                    transferResourceIndex.emplace(resPtr, static_cast<UINT>(i));
                }
            }
        } catch (...) {
            ClearTransferResourceIndex();
            return false;
        }
        transferResourceIndexActive = true;
        transferResourceIndexedSize = transferResources.size();
        transferResourceIndexedTail = transferResourceIndexedSize > 0u
            ? transferResources[transferResourceIndexedSize - 1u].Get()
            : nullptr;
        return true;
    }

    void SyncTransferResourceIndex() noexcept
    {
        if (!transferResourceIndexActive) {
            return;
        }
        const std::size_t currentSize = transferResources.size();
        if (currentSize < transferResourceIndexedSize ||
            (transferResourceIndexedSize > 0u &&
             transferResources[transferResourceIndexedSize - 1u].Get() != transferResourceIndexedTail)) {
            ClearTransferResourceIndex();
            return;
        }
        if (currentSize == transferResourceIndexedSize) {
            return;
        }
        try {
            if (transferResourceIndex.bucket_count() < currentSize) {
                transferResourceIndex.reserve(currentSize);
            }
            for (std::size_t i = transferResourceIndexedSize; i < currentSize; ++i) {
                if (i >= UINT_MAX) {
                    ClearTransferResourceIndex();
                    return;
                }
                const auto* const resPtr = transferResources[i].Get();
                if (resPtr &&
                    transferResourceIndex.find(resPtr) == transferResourceIndex.end()) {
                    transferResourceIndex.emplace(resPtr, static_cast<UINT>(i));
                }
            }
            transferResourceIndexedSize = currentSize;
            transferResourceIndexedTail = currentSize > 0u
                ? transferResources[currentSize - 1u].Get()
                : nullptr;
        } catch (...) {
            ClearTransferResourceIndex();
        }
    }

    void PrepareTransferResources() noexcept
    {
        if (transferResourcesGeneration != recordingGeneration) {
            if (transferResources.capacity() > 32768u) {
                decltype(transferResources){}.swap(transferResources);
            } else {
                transferResources.clear();
            }
            ClearTransferResourceIndex();
            transferResourcesGeneration = recordingGeneration;
        }
    }

    // Unique keepalive append for the current recording generation. Identity is
    // the canonical ID3D12Resource* raw pointer held in transferResources.
    // Returns the existing or new index, or UINT_MAX on null or OOM.
    UINT AppendTransferResourceUnique(ID3D12Resource* res) noexcept
    {
        PrepareTransferResources();
        if (!res) {
            return UINT_MAX;
        }
        SyncTransferResourceIndex();
        const auto findLinear = [&]() noexcept -> UINT {
            for (std::size_t i = transferResources.size(); i > 0u; --i) {
                if (transferResources[i - 1u].Get() == res) {
                    return static_cast<UINT>(i - 1u);
                }
            }
            return UINT_MAX;
        };
        constexpr std::size_t kTransferResourceHashThreshold = 32u;
        if (!transferResourceIndexActive &&
            transferResources.size() < kTransferResourceHashThreshold) {
            if (const UINT existing = findLinear(); existing != UINT_MAX) {
                return existing;
            }
        } else {
            if (!transferResourceIndexActive && !RebuildTransferResourceIndex()) {
                if (const UINT existing = findLinear(); existing != UINT_MAX) {
                    return existing;
                }
            }
            if (transferResourceIndexActive) {
                const auto it = transferResourceIndex.find(res);
                if (it != transferResourceIndex.end()) {
                    if (it->second < transferResources.size() &&
                        transferResources[it->second].Get() == res) {
                        return it->second;
                    }
                    ClearTransferResourceIndex();
                    if (const UINT existing = findLinear(); existing != UINT_MAX) {
                        return existing;
                    }
                }
            }
        }
        if (transferResources.size() >= UINT_MAX) {
            return UINT_MAX;
        }
        const auto newIndex = static_cast<UINT>(transferResources.size());
        try {
            transferResources.emplace_back(res);
        } catch (...) {
            return UINT_MAX;
        }
        if (transferResourceIndexActive) {
            try {
                transferResourceIndex.emplace(res, newIndex);
                transferResourceIndexedSize = transferResources.size();
                transferResourceIndexedTail = res;
            } catch (...) {
                ClearTransferResourceIndex();
            }
        }
        return newIndex;
    }

    bool RetainTransferResource(ID3D12Resource* res) noexcept
    {
        return AppendTransferResourceUnique(res) != UINT_MAX;
    }

    std::size_t CheckpointTransferResources() const noexcept
    {
        return transferResources.size();
    }

    void RollbackTransferResources(std::size_t checkpoint) noexcept
    {
        const std::size_t oldSize = transferResources.size();
        if (checkpoint >= oldSize) {
            return;
        }
        if (checkpoint == 0u) {
            transferResources.clear();
            ClearTransferResourceIndex();
            return;
        }
        if (transferResourceIndexActive) {
            if (transferResourceIndexedSize != oldSize ||
                (transferResourceIndexedSize > 0u &&
                 transferResources[transferResourceIndexedSize - 1u].Get() != transferResourceIndexedTail)) {
                ClearTransferResourceIndex();
            } else {
                for (std::size_t i = checkpoint; i < oldSize; ++i) {
                    if (const auto* const resPtr = transferResources[i].Get()) {
                        const auto it = transferResourceIndex.find(resPtr);
                        // Keep entries whose first occurrence is strictly before checkpoint.
                        if (it != transferResourceIndex.end() && it->second >= checkpoint) {
                            transferResourceIndex.erase(it);
                        }
                    }
                }
            }
        }
        transferResources.resize(checkpoint);
        if (transferResourceIndexActive) {
            transferResourceIndexedSize = checkpoint;
            transferResourceIndexedTail = transferResources[checkpoint - 1u].Get();
        }
    }

    HRESULT RetainTransferResources(std::span<ID3D12Resource* const> resources) noexcept
    {
        const std::size_t checkpoint = CheckpointTransferResources();
        for (auto* resource : resources) {
            if (!RetainTransferResource(resource)) {
                RollbackTransferResources(checkpoint);
                return E_OUTOFMEMORY;
            }
        }
        return S_OK;
    }

    void DetachTransferResources(std::vector<ComPtr<ID3D12Resource>>& out) noexcept
    {
        out.swap(transferResources);
        ClearTransferResourceIndex();
        transferResourcesGeneration = 0ull;
    }

    void ResetTransferResources(std::size_t capLimit = 32768u) noexcept
    {
        if (transferResources.data() != nullptr) {
            if (transferResources.capacity() > capLimit) {
                decltype(transferResources){}.swap(transferResources);
            } else if (!transferResources.empty()) {
                transferResources.clear();
            }
        }
        ClearTransferResourceIndex();
        transferResourcesGeneration = recordingGeneration;
    }
    std::vector<WritableBufferOwnershipChange> writableBufferOwnership;
    std::shared_ptr<const PredicatedBufferCopyResult> MarkBufferCopyWrite(
        ID3D12Resource* native, UINT64 begin, UINT64 end, bool conditional) noexcept;
    HRESULT RecordBufferCopy(ID3D12Resource* dest, UINT64 destOffset,
        ID3D12Resource* source, UINT64 sourceOffset, UINT64 bytes);
    std::shared_ptr<pc_compat::ScarlettUmaUploader> umaUploader;
    std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry> resourceRegistry;
    std::shared_ptr<pc_compat::ScarlettSrvBackingResolver> srvBacking;
    pipeline_binding::VertexBufferStagingPool vertexBufferStaging;
    pc_compat::ScarlettTimestampReadback timestamps;
    std::shared_ptr<pc_compat::ScarlettDescriptorBridge> descriptors;
    std::shared_ptr<ActivePassSharedState> activePassShared;
    pc_compat::ScarlettClearResources clearResources;
    struct BoundDescriptorHeap {
        ID3D12DescriptorHeap* native = nullptr;
        ComPtr<IUnknown> owner;
        bool directlyIndexed = false;

        BoundDescriptorHeap() = default;
        explicit BoundDescriptorHeap(ID3D12DescriptorHeap* visible, IUnknown* titleOwner = nullptr) noexcept
            : native(visible), owner(titleOwner ? titleOwner : visible) {}
    };
    std::vector<BoundDescriptorHeap> boundDescriptorHeaps;
    bool RetainDirectlyIndexedHeap(ID3D12DescriptorHeap* heap) noexcept;
    std::shared_ptr<pipeline_binding::GraphicsPipelineRegistry> pipelineRegistry;
    pipeline_binding::GraphicsPipelineRecording graphicsRecording;
    std::shared_ptr<pc_compat::scarlett_compute::ComputePipelineRegistry> computeRegistry;
    std::shared_ptr<pc_compat::scarlett_compute::RootSignatureCatalog> rootSignatureCatalog;
    pc_compat::scarlett_compute::ComputeCommandRecording computeRecording;
    pc_compat::scarlett_compute::StagedRootConstants stagedGraphicsRootConstants;
    static constexpr UINT kTranslatedGraphicsRootSlots =
        pc_compat::scarlett_compute::StagedRootConstants::kMaxParams;
    std::array<pc_compat::translated_gfx::StagedGraphicsTable, kTranslatedGraphicsRootSlots>
        translatedGraphicsTables{};
    std::array<pc_compat::translated_gfx::StagedGraphicsRootDescriptor, kTranslatedGraphicsRootSlots>
        translatedGraphicsRootDescriptors{};
    std::vector<ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease>> dynamicTableLeases;
    // Reusable per-dispatch scratch for native Compute TryRecordNativeDispatch.
    // Always cleared before returning from RecordComputeWorkload so no strong
    // lease references linger past a dispatch.
    std::vector<ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease>>
        nativeComputeBoundLeasesScratch;
    std::vector<ID3D12Resource*> mappedTexReadbackWrites;
    UINT64 dynamicTableLeasesGeneration = 0ull;
    // Pointer-to-first-index map for large recordings. It is built lazily at
    // the hash threshold and kept in sync by every lease mutation entry
    // (Append/Rollback/Transfer/Detach/Prepare); the size check in Append
    // catches a generation reset that bypassed those entries.
    std::unordered_map<const pc_compat::ScarlettDescriptorBridge::DynamicTableLease*, UINT>
        dynamicTableLeaseIndex;
    bool dynamicTableLeaseIndexActive = false;
    std::size_t dynamicTableLeaseIndexedSize = 0u;

    void ClearDynamicTableLeaseIndex() noexcept
    {
        if (dynamicTableLeaseIndex.bucket_count() > 512u) {
            decltype(dynamicTableLeaseIndex){}.swap(dynamicTableLeaseIndex);
        } else {
            dynamicTableLeaseIndex.clear();
        }
        dynamicTableLeaseIndexActive = false;
        dynamicTableLeaseIndexedSize = 0u;
    }

    bool RebuildDynamicTableLeaseIndex() noexcept
    {
        try {
            dynamicTableLeaseIndex.clear();
            dynamicTableLeaseIndex.reserve(dynamicTableLeases.size());
            for (std::size_t i = 0u; i < dynamicTableLeases.size(); ++i) {
                const auto* const leasePtr = dynamicTableLeases[i].Get();
                if (leasePtr &&
                    dynamicTableLeaseIndex.find(leasePtr) == dynamicTableLeaseIndex.end()) {
                    dynamicTableLeaseIndex.emplace(leasePtr, static_cast<UINT>(i));
                }
            }
        } catch (...) {
            ClearDynamicTableLeaseIndex();
            return false;
        }
        dynamicTableLeaseIndexActive = true;
        dynamicTableLeaseIndexedSize = dynamicTableLeases.size();
        return true;
    }

    // Unique append for the current recording generation. Identity is the
    // lease object pointer only: distinct lease objects are never merged,
    // even when they describe the same table. Returns the existing index
    // for a duplicate, UINT_MAX for a null lease or allocation failure.
    // Test-only allocation-failure injection for the push_back below
    // (countdown of appends remaining before failure; -1 disarmed).
    static void ArmDynamicTableLeaseAppendFailureForTest(int countdown) noexcept;
    static bool ConsumeDynamicTableLeaseAppendFailureForTest() noexcept;
    static std::atomic<int> s_dynamicTableLeaseAppendFailureCountdownForTest;
    UINT AppendDynamicTableLeaseUnique(
        ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease) noexcept
    {
        PrepareDynamicTableLeases();
        if (!lease) {
            return UINT_MAX;
        }
        const auto* const leasePtr = lease.Get();
        const auto findLinear = [&]() noexcept -> UINT {
            for (std::size_t i = 0u; i < dynamicTableLeases.size(); ++i) {
                if (dynamicTableLeases[i].Get() == leasePtr) {
                    return static_cast<UINT>(i);
                }
            }
            return UINT_MAX;
        };
        if (dynamicTableLeaseIndexActive &&
            dynamicTableLeaseIndexedSize != dynamicTableLeases.size()) {
            ClearDynamicTableLeaseIndex();
        }
        constexpr std::size_t kDynamicTableLeaseHashThreshold = 64u;
        if (!dynamicTableLeaseIndexActive &&
            dynamicTableLeases.size() < kDynamicTableLeaseHashThreshold) {
            if (const UINT existing = findLinear(); existing != UINT_MAX) {
                return existing;
            }
        } else {
            if (!dynamicTableLeaseIndexActive && !RebuildDynamicTableLeaseIndex()) {
                if (const UINT existing = findLinear(); existing != UINT_MAX) {
                    return existing;
                }
            }
            if (dynamicTableLeaseIndexActive) {
                const auto it = dynamicTableLeaseIndex.find(leasePtr);
                if (it != dynamicTableLeaseIndex.end()) {
                    if (it->second < dynamicTableLeases.size() &&
                        dynamicTableLeases[it->second].Get() == leasePtr) {
                        return it->second;
                    }
                    ClearDynamicTableLeaseIndex();
                    if (const UINT existing = findLinear(); existing != UINT_MAX) {
                        return existing;
                    }
                }
                // A hash miss is trusted: Append/Rollback/Transfer/Detach/
                // Prepare are the only mutation entries and each keeps the
                // index in sync with the vector.
            }
        }
        if (dynamicTableLeases.size() >= UINT_MAX) {
            return UINT_MAX;
        }
        const auto newIndex = static_cast<UINT>(dynamicTableLeases.size());
        if (ConsumeDynamicTableLeaseAppendFailureForTest()) {
            return UINT_MAX;
        }
        try {
            dynamicTableLeases.push_back(std::move(lease));
        } catch (...) {
            return UINT_MAX;
        }
        if (dynamicTableLeaseIndexActive) {
            try {
                dynamicTableLeaseIndex.emplace(leasePtr, newIndex);
                dynamicTableLeaseIndexedSize = dynamicTableLeases.size();
            } catch (...) {
                ClearDynamicTableLeaseIndex();
            }
        }
        return newIndex;
    }

    // Append with retention fallback for post-dispatch handoff: the unique
    // append receives a copy, so its failure leaves the caller's lease alive
    // for direct append into the submission-visible container (the caller
    // pre-reserved capacity before recording). Returns false only if
    // retention failed twice; the lease then remains with the caller.
    [[nodiscard]] bool AppendDynamicTableLeaseRetainingOnFailure(
        ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease>& lease) noexcept
    {
        if (!lease) {
            return true;
        }
        if (AppendDynamicTableLeaseUnique(lease) != UINT_MAX) {
            return true;
        }
        ClearDynamicTableLeaseIndex();
        try {
            dynamicTableLeases.push_back(std::move(lease));
        } catch (...) {
            return false;
        }
        return true;
    }

    void RollbackDynamicTableLeases(std::size_t count) noexcept
    {
        if (count == dynamicTableLeases.size()) {
            return;
        }
        ClearDynamicTableLeaseIndex();
        try {
            dynamicTableLeases.resize(count);
        } catch (...) {
        }
    }

    // Sealed-prefix split: the destination inherits the leases, their index,
    // and the generation stamp; this list keeps its generation stamp.
    void TransferDynamicTableLeasesTo(ScarlettCommandList& destination) noexcept
    {
        destination.dynamicTableLeases.swap(dynamicTableLeases);
        destination.dynamicTableLeaseIndex.swap(dynamicTableLeaseIndex);
        std::swap(destination.dynamicTableLeaseIndexActive, dynamicTableLeaseIndexActive);
        std::swap(destination.dynamicTableLeaseIndexedSize, dynamicTableLeaseIndexedSize);
        destination.dynamicTableLeasesGeneration = dynamicTableLeasesGeneration;
    }

    void DetachDynamicTableLeases(
        std::vector<ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease>>& out) noexcept
    {
        out.swap(dynamicTableLeases);
        ClearDynamicTableLeaseIndex();
        dynamicTableLeasesGeneration = 0ull;
    }

    // All descriptor producers share the recording's lease owner. Queue
    // submission and sealed prefixes retain these same leases until retirement.
    void PrepareDynamicTableLeases() noexcept
    {
        if (dynamicTableLeasesGeneration != recordingGeneration) {
            if (dynamicTableLeases.capacity() > 512u) {
                decltype(dynamicTableLeases){}.swap(dynamicTableLeases);
            } else {
                dynamicTableLeases.clear();
            }
            ClearDynamicTableLeaseIndex();
            if (mappedTexReadbackWrites.capacity() > 64u) {
                decltype(mappedTexReadbackWrites){}.swap(mappedTexReadbackWrites);
            } else {
                mappedTexReadbackWrites.clear();
            }
            dynamicTableLeasesGeneration = recordingGeneration;
        }
    }

    UINT64 cpuCopyMutationEpoch = 0ull;
    UINT64 indirectClampBarrierEpoch = 1ull;

    void ResetTranslatedGraphicsArguments() noexcept
    {
        translatedGraphicsTables = {};
        translatedGraphicsRootDescriptors = {};
        PrepareDynamicTableLeases();
    }

    void InvalidateTranslatedGraphicsArgument(UINT slot) noexcept
    {
        if (slot < kTranslatedGraphicsRootSlots) {
            translatedGraphicsTables[slot] = {};
            translatedGraphicsRootDescriptors[slot] = {};
        }
    }

    // Restores desktop descriptor heaps, RTV/DSV attachments, viewports, scissors, and
    // primitive topology after an internal graphics pass (such as a depth-plane UAV twin blit)
    // executes mid-list on a DIRECT command list.
    void RestoreDesktopGraphicsAndHeapsAfterInternalBlit() noexcept
    {
        if (!desktop) {
            return;
        }
        desktopGfxCache.InvalidateAll();
        computeRecording.InvalidateDesktopPipeline();
        activeDesktopGraphicsRoot = nullptr;
        desktopGraphicsRootClobbered = true;
        if (activeDesktopDescriptorHeapCount > 0u) {
            const UINT heapCount = (std::min)(
                activeDesktopDescriptorHeapCount,
                static_cast<UINT>(activeDesktopDescriptorHeaps.size()));
            bool allValid = true;
            for (UINT i = 0u; i < heapCount; ++i) {
                if (!activeDesktopDescriptorHeaps[i]) {
                    allValid = false;
                    break;
                }
            }
            if (allValid) {
                desktop->SetDescriptorHeaps(heapCount, activeDesktopDescriptorHeaps.data());
            }
        }
        if (desktop->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
            return;
        }
        const UINT rtvCount = (attachmentScratch.rtvHeap && clearAttachments.count > 0u)
            ? (std::min)(clearAttachments.count, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT))
            : 0u;
        D3D12_CPU_DESCRIPTOR_HANDLE rtvStart{};
        if (rtvCount > 0u) {
            rtvStart = attachmentScratch.rtvHeap->GetCPUDescriptorHandleForHeapStart();
        }
        const bool hasDsv = (attachmentScratch.dsvHeap != nullptr && clearAttachments.depth.resource != nullptr);
        D3D12_CPU_DESCRIPTOR_HANDLE dsvStart{};
        if (hasDsv) {
            dsvStart = attachmentScratch.dsvHeap->GetCPUDescriptorHandleForHeapStart();
        }
        desktop->OMSetRenderTargets(
            rtvCount,
            rtvCount > 0u ? &rtvStart : nullptr,
            TRUE,
            hasDsv ? &dsvStart : nullptr);
        if (viewportStateSet) {
            const UINT vpCount = (std::min)(
                lastViewportCount, static_cast<UINT>(lastViewports.size()));
            desktop->RSSetViewports(vpCount, vpCount ? lastViewports.data() : nullptr);
        }
        if (scissorStateSet) {
            const UINT scCount = (std::min)(
                lastScissorCount, static_cast<UINT>(lastScissors.size()));
            desktop->RSSetScissorRects(scCount, scCount ? lastScissors.data() : nullptr);
        }
        desktop->OMSetStencilRef(lastStencilRef);
        desktop->OMSetBlendFactor(lastBlendFactor.data());
        if (hasLastDepthBounds) {
            if (ID3D12GraphicsCommandList1* const list1 = AcquireDesktopList1()) {
                list1->OMSetDepthBounds(lastDepthBoundsMin, lastDepthBoundsMax);
            }
        }
        if (topology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED) {
            desktop->IASetPrimitiveTopology(topology);
        }
        RestoreShadingRateAfterInternalBlit(this);
    }

    [[nodiscard]] bool TryRecordTranslatedGraphics(const TranslatedGraphicsCommand& command) noexcept;
    [[nodiscard]] bool TryRecordTranslatedExecuteIndirect(
        void* cmdSig, UINT maxCount, void* argBuffer, UINT64 argOffset,
        void* countBuffer, UINT64 countOffset, void* caller = nullptr) noexcept;
    [[nodiscard]] bool TryRecordTranslatedIndirectCompute(
        ID3D12CommandSignature* cmdSig, UINT maxCount, ID3D12Resource* clampedArgs,
        UINT64 clampedArgOffset, ID3D12Resource* countBuf, UINT64 countOffset,
        bool* outMayMutateLiveBatchInputs = nullptr,
        bool mutatesRootConstants = false) noexcept;
    void FinalizeTranslatedIndirectScratch() noexcept;

    void NotifyIndirectClampBarrierOrWrite(
        ID3D12Resource* targetResource,
        bool marksUnrestoredDefaultWrite = true) noexcept
    {
        if (marksUnrestoredDefaultWrite) {
            hasUnrestoredDefaultWrite = true;
        }
        if (!targetResource) {
            ++indirectClampBarrierEpoch;
            if (indirectClampScratch && !indirectClampScratch->IsLiveBatchGpuImmutableInputsOnly()) {
                indirectClampScratch->CloseLiveBatch();
            }
            return;
        }
        if (indirectClampScratch) {
            // Evict only the modified resource slot so future appends reading
            // targetResource fail InputLayoutChanged and reopen cleanly after
            // this write/barrier, while unrelated live-batch inputs stay open.
            (void)indirectClampScratch->InvalidateLiveBatchResource(targetResource);
        }
    }
    void NoteRestoredAttachmentTargets(uint64_t targetHash) noexcept
    {
        if (targetHash == 0ull) {
            return;
        }
        if (restoredAttachmentTargetHash == 0ull) {
            restoredAttachmentTargetHash = targetHash;
        } else if (restoredAttachmentTargetHash != targetHash) {
            restoredAttachmentTargetHash = UINT64_MAX;
        }
    }
    void NoteTranslatedGraphicsDecayEffects(
        const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan,
        bool mayWriteUav,
        bool recordedUploads,
        bool hadUavShadows) noexcept
    {
        if (mayWriteUav || recordedUploads || hadUavShadows || plan.memory.Required()) {
            hasUnrestoredDefaultWrite = true;
        }
        auto stageMayReadTex = [](const pc_compat::translated_shader_cache::TranslatedStagePlan& s) noexcept -> bool {
            if (pc_compat::translated_shader_cache::UsesDirectResourceHeapTextureRead(s.featureMask)) {
                return true;
            }
            for (const auto& span : s.tableSpans) {
                if (span.MayAccessTextureSrv()) {
                    return true;
                }
            }
            return false;
        };
        if (plan.hasPs && stageMayReadTex(plan.ps)) {
            implicitTexReadStageMask |= 1u;
        }
        if (stageMayReadTex(plan.hasMs ? plan.ms : plan.vs)) {
            implicitTexReadStageMask |= 2u;
        }
    }
    // Call after any existing custom handler has declined a verified direct dispatch.
    [[nodiscard]] static bool TryDispatchTranslatedMesh(
        ScarlettCommandList* self, UINT groupsX, UINT groupsY, UINT groupsZ, void* caller) noexcept;
    std::shared_ptr<pc_compat::ScarlettIndirectClampPass> indirectClampPass;
    std::unique_ptr<pc_compat::ScarlettIndirectClampPass::ListScratch> indirectClampScratch;
    std::shared_ptr<pc_compat::ScarlettTranslatedPageDirectory> translatedPageDirectory;
    bool slotMemoryUsedInList = false;
    // Set when a direct-bank CBV_SRV_UAV root descriptor table was bound without a
    // DynamicTableLease; tells queue submission that lease retention alone does not
    // enumerate every view-heap resource reachable by the recording (A03/R129 fail-closed).
    bool hasUnleasedDirectViewTable = false;
    bool hasUnrestoredDefaultWrite = false;
    uint8_t implicitTexReadStageMask = 0u; // bit0=PS tex SRV, bit1=VS/MS/CS non-pixel tex SRV
    uint64_t restoredAttachmentTargetHash = 0ull;
    ComPtr<IUnknown> gpuPassProfileLease;
    ComPtr<IUnknown> gbufferCaptureLease;
    std::vector<ComPtr<IUnknown>> gbufferDrawBeforeLeases;
    pc_compat::ScarlettCaptureFrame gbufferCaptureFrame{};
    ComPtr<ID3D12Resource> gbufferCaptureRt0;
    ComPtr<ID3D12Resource> gbufferCaptureRt1;
    ComPtr<ID3D12Resource> gbufferCaptureDsv;
    DXGI_FORMAT gbufferCaptureRt0Format = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT gbufferCaptureRt1Format = DXGI_FORMAT_UNKNOWN;
    pc_compat::ScarlettGbufferCapture::DsvView gbufferCaptureDsvView{};
    UINT gbufferCaptureDraws = 0u;
    UINT gbufferCaptureRtCount = 0u;
    ComPtr<pc_compat::ScarlettTranslatedPageDirectory::RecordingReferences> slotMemoryReferences;
    std::unordered_set<uint64_t> slotMemoryRawWritePages; // bounded CPU-visible output candidates
    bool bvhRaytracingActive = false;
    const void* graphicsPipelineIdentity = nullptr;
    std::optional<UINT64> quadSampleMask;
    const void* lastBoundTitleRoot = nullptr;
    ID3D12RootSignature* activeDesktopGraphicsRoot = nullptr;
    bool desktopGraphicsRootClobbered = false;
    std::array<ID3D12DescriptorHeap*, 2> activeDesktopDescriptorHeaps{};
    UINT activeDesktopDescriptorHeapCount = 0;
    pc_compat::ScarlettBoundAttachments clearAttachments{};
    pc_compat::ScarlettAttachmentScratch attachmentScratch{};
    // A recording generation is local to a wrapper; a recycled wrapper/native
    // address must never recover another object's thread-local binding cache.
    inline static std::atomic<UINT64> nextBindingIdentity{1};
    const UINT64 bindingIdentity = nextBindingIdentity.fetch_add(1, std::memory_order_relaxed);
    UINT64 recordingGeneration = 1;
    bool lastPipelineWasCompute = false;
    UINT64 lastStagedVbVa = 0;
    UINT lastStagedVbBytes = 0;
    UINT lastStagedVbStride = 0;
    UINT64 lastStagedIbVa = 0;
    UINT lastStagedIbBytes = 0;
    D3D12_INDEX_BUFFER_VIEW lastNativeIbView{};
    ID3D12Resource* lastStagedIbResource = nullptr;
    UINT64 lastStagedIbGen = 0ull;
    UINT64 lastStagedIbRegistryEpoch = 0ull;
    DXGI_FORMAT lastStagedIbFormat = DXGI_FORMAT_UNKNOWN;
    UINT lastStagedIbClampedBytes = 0u;
    pc_compat::translated_gfx::TranslatedGraphicsStateCache desktopGfxCache{};

    void SetQuadSampleMask(std::optional<UINT64> mask) noexcept
    {
        if (quadSampleMask != mask) {
            quadSampleMask = mask;
            // A graphics indirect command can bind another effective PSO before
            // the next direct draw consults its saved overlay.
            desktopGfxCache.overlayValid = false;
        }
    }

    ComPtr<ID3D12GraphicsCommandList1> cachedDesktopList1;
    bool desktopList1Queried = false;
    ComPtr<ID3D12GraphicsCommandList6> cachedDesktopList6;
    bool desktopList6Queried = false;
    mutable ComPtr<ID3D12Resource> cachedZeroStrideResource;
    mutable ID3D12Device* cachedZeroStrideDev = nullptr;

    void ResetCachedDesktopInterfaces() noexcept
    {
        cachedDesktopList1.Reset();
        desktopList1Queried = false;
        cachedDesktopList6.Reset();
        desktopList6Queried = false;
    }

    void ClearStagedIbFastCache() noexcept
    {
        lastStagedIbResource = nullptr;
        lastStagedIbGen = 0ull;
        lastStagedIbRegistryEpoch = 0ull;
        lastStagedIbFormat = DXGI_FORMAT_UNKNOWN;
        lastStagedIbClampedBytes = 0u;
    }

    ID3D12GraphicsCommandList1* AcquireDesktopList1() noexcept
    {
        if (!desktopList1Queried && desktop) {
            desktopList1Queried = true;
            (void)desktop.As(&cachedDesktopList1);
        }
        return cachedDesktopList1.Get();
    }

    ID3D12GraphicsCommandList6* AcquireDesktopList6() noexcept
    {
        if (!desktopList6Queried && desktop) {
            desktopList6Queried = true;
            (void)desktop.As(&cachedDesktopList6);
        }
        return cachedDesktopList6.Get();
    }
    bool viewportStateSet = false; // Includes explicit zero-count binds.
    std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> lastViewports{};
    UINT lastViewportCount = 0u;
    bool scissorStateSet = false;
    std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> lastScissors{};
    UINT lastScissorCount = 0u;
    bool hasLastDepthBounds = false;
    FLOAT lastDepthBoundsMin = 0.0f;
    FLOAT lastDepthBoundsMax = 1.0f;
    // SetPixelShaderDepthForceZOrderX (0x258): late-Z forcing is a
    // recording-state property of the list; desktop D3D12 has no per-list
    // equivalent command, so the value is retained for lifecycle and for
    // translated-draw decisions. Shaders that write SV_Depth already force
    // late-Z on desktop hardware.
    bool pixelShaderDepthForceZOrder = false;
    UINT lastStencilRef = 0u;
    std::array<FLOAT, 4> lastBlendFactor{1.0f, 1.0f, 1.0f, 1.0f};
    CachedDeviceFeatures cachedFeatures{};
    D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    using ExternalPassNotifierDeleter = void (*)(pc_compat::IScarlettExternalPassNotifier*) noexcept;
    std::unique_ptr<pc_compat::IScarlettExternalPassNotifier, ExternalPassNotifierDeleter> externalPassNotifier{nullptr, nullptr};
    bool hasFrameWrites = false;
    std::atomic<ULONG> refs{1};
    HRESULT recordingStatus = S_OK;
    bool poolView = false;
    bool standardView = false;
    bool closed = false;
    ComPtr<ID3D12Device> cachedDesktopDevice;

    struct RecentOpTrace {
        UINT32 seq = 0u;
        UINT8 kind = 0u; // 1=CS_DISP, 2=CS_IND, 3=GFX_DRAW, 4=GFX_IND, 5=GFX_MESH
        UINT8 flags = 0u;
        std::array<uint8_t, 8> shaPrefix{};
        UINT32 x = 0u;
        UINT32 y = 0u;
        UINT32 z = 0u;
        UINT64 detail = 0ull;
    };
    static constexpr size_t kRecentOpTraceCapacity = 256u;
    std::array<RecentOpTrace, kRecentOpTraceCapacity> recentOps{};
    UINT32 recentOpTotal = 0u;

    void PushRecentOpTrace(UINT8 kind, const uint8_t* sha8, UINT32 x, UINT32 y, UINT32 z,
                           UINT64 detail = 0ull, UINT8 flags = 0u,
                           const uint8_t* pixelSha8 = nullptr, const void* nativePso = nullptr) noexcept
    {
        // Recording and graphics-state reuse use the count even when no trace is requested.
        const UINT32 seq = recentOpTotal++;
        if (!RecentOpTraceEnabled()) return;
        auto& slot = recentOps[seq % kRecentOpTraceCapacity];
        slot.seq = seq;
        slot.kind = kind;
        slot.flags = flags;
        slot.shaPrefix = {};
        if (sha8) {
            std::memcpy(slot.shaPrefix.data(), sha8, slot.shaPrefix.size());
        }
        slot.x = x;
        slot.y = y;
        slot.z = z;
        slot.detail = detail;
        if (pc_compat::ScarlettGbufferCapture::TraceRecordingFrame(activePassShared
                ? activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed) + 1u : 0u)) {
            UINT64 sha = 0;
            std::memcpy(&sha, slot.shaPrefix.data(), sizeof(sha));
            sync_diag::Note(sync_diag::NativeListRecentOp,
                sync_diag::Ptr(desktop.Get()), recordingGeneration, seq, sha,
                UINT64(x) | (UINT64(y) << 32),
                UINT64(z) | (UINT64(kind) << 32) | (UINT64(flags) << 40), detail);
            if (pixelSha8) {
                UINT64 pixel = 0;
                std::memcpy(&pixel, pixelSha8, sizeof(pixel));
                // Keep the pixel shader and attachments beside the operation. An indirect
                // draw's normal detail field is its argument offset, not the pixel shader.
                sync_diag::Note(sync_diag::CapturePixelBinding,
                    sync_diag::Ptr(desktop.Get()), recordingGeneration, seq, pixel,
                    sync_diag::Ptr(nativePso),
                    sync_diag::Ptr(desktopGfxCache.boundRtvCount != 0u ? desktopGfxCache.boundRtvResources[0] : nullptr),
                    sync_diag::Ptr(desktopGfxCache.boundHasDsv ? clearAttachments.depth.resource.Get() : nullptr));
            }
        }
    }

    ScarlettCommandList(ComPtr<ID3D12GraphicsCommandList>&& native, ID3D12CommandAllocator* initialAllocator,
                        bool inPool, const std::shared_ptr<pc_compat::ScarlettDescriptorBridge>& bridge,
                        IUnknown* parentDevice = nullptr)
        : guestDevice(parentDevice), desktop(std::move(native)), allocator(initialAllocator),
          descriptors(bridge), poolView(inPool)
    {
        if (desktop) {
            desktop->GetDevice(IID_PPV_ARGS(&cachedDesktopDevice));
        }
    }

    ~ScarlettCommandList() = default;

    static void* Alloc40BitScratchBlock(SIZE_T sizeBytes) noexcept;
    static void* STDMETHODCALLTYPE AllocateCommandBufferMemoryX(
        ScarlettCommandList* self, UINT sizeInBytes, UINT alignment);
    void TraceIdentity(const char* event) const noexcept;
    void RecordFailure(const char* opName, UINT slot, void* caller, HRESULT hr,
                       UINT64 arg0 = 0, UINT64 arg1 = 0, UINT64 arg2 = 0) noexcept;
    static HRESULT STDMETHODCALLTYPE QueryInterface(void* list, REFIID iid, void** out);
    static ULONG STDMETHODCALLTYPE AddRef(void* list);
    static ULONG STDMETHODCALLTYPE Release(void* list);
    static HRESULT STDMETHODCALLTYPE Close(void* list);
    static void STDMETHODCALLTYPE SetGraphicsPipelineX(ScarlettCommandList* self, const void* titlePipeline);
    static void STDMETHODCALLTYPE SetGraphicsRootSignatureX(ScarlettCommandList* self, const void* titleRoot);
    static void STDMETHODCALLTYPE SetGraphicsRoot32BitConstantsX(
        ScarlettCommandList* self, UINT rootParameterIndex, UINT num32BitValues,
        const void* pSrcData, UINT destOffsetIn32BitValues);
    static void STDMETHODCALLTYPE SetComputeRootSignatureX(ScarlettCommandList* self, const void* titleRoot);
    static void STDMETHODCALLTYPE SetComputeRootDescriptorTableX(
        ScarlettCommandList* self, UINT rootParameterIndex, UINT64 baseDescriptor);
    static void STDMETHODCALLTYPE SetComputeRoot32BitConstantX(
        ScarlettCommandList* self, UINT rootParameterIndex, UINT srcData, UINT destOffsetIn32BitValues);
    static void STDMETHODCALLTYPE SetComputeRoot32BitConstantsX(
        ScarlettCommandList* self, UINT rootParameterIndex, UINT num32BitValues,
        const void* pSrcData, UINT destOffsetIn32BitValues);
    static void STDMETHODCALLTYPE SetComputeRootCbvX(
        ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation);
    static void STDMETHODCALLTYPE SetComputeRootSrvX(
        ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation);
    static void STDMETHODCALLTYPE SetComputeRootUavX(
        ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation);

    // Defined out-of-line in d3d12_xs_cmdlist_binding.cpp and explicitly instantiated for 0x70 / 0x280.
    template<UINT Slot>
    static void DispatchCommon(
        ScarlettCommandList* self, const char* opName,
        UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags, void* caller);

    template<class Record>
    void RecordGraphicsState(const char* opName, UINT slot, void* caller, Record&& record,
                             UINT64 arg0 = 0, UINT64 arg1 = 0, UINT64 arg2 = 0)
    {
        if (FAILED(recordingStatus)) {
            return;
        }
        HRESULT hr = DXGI_ERROR_INVALID_CALL;
        if (!closed && desktop->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            hr = pipeline_binding::detail::ValidateVtableRecording(stream);
            if (SUCCEEDED(hr)) {
                hr = record(*desktop.Get());
            }
        }
        if (FAILED(hr)) {
            RecordFailure(opName, slot, caller, hr, arg0, arg1, arg2);
        }
    }

    static void STDMETHODCALLTYPE SetStencilRefX(ScarlettCommandList* self, UINT ref);
    static void STDMETHODCALLTYPE SetBlendFactorX(ScarlettCommandList* self, const FLOAT* factors);
    static void STDMETHODCALLTYPE SetScissorRectsX(ScarlettCommandList* self, UINT count, const D3D12_RECT* rects);
    static void STDMETHODCALLTYPE SetViewportsX(ScarlettCommandList* self, UINT count, const D3D12_VIEWPORT* viewports);
    static void STDMETHODCALLTYPE SetDepthBoundsX(ScarlettCommandList* self, FLOAT minimum, FLOAT maximum);
    static void STDMETHODCALLTYPE SetIndexBufferX(ScarlettCommandList* self, const D3D12_INDEX_BUFFER_VIEW* titleView);
    static void STDMETHODCALLTYPE SetGraphicsState258X(ScarlettCommandList* self, UINT value);
    static void STDMETHODCALLTYPE SetSampleCoverageMaskX(ScarlettCommandList* self, UINT64 mask);
    static void STDMETHODCALLTYPE SetRenderTargetsX(ScarlettCommandList* self, UINT count,
        const D3D12_CPU_DESCRIPTOR_HANDLE* targets, BOOL contiguous, const D3D12_CPU_DESCRIPTOR_HANDLE* depth);

    static void STDMETHODCALLTYPE DrawIndexedInstancedX(
        ScarlettCommandList* self, UINT indexCount, UINT instanceCount,
        UINT startIndex, INT baseVertex, UINT startInstance, void* caller);
    static void STDMETHODCALLTYPE DrawInstancedX(ScarlettCommandList* self, UINT vertexCount, UINT instanceCount,
                                                  UINT startVertex, UINT startInstance, void* caller);
    static void STDMETHODCALLTYPE SetVertexBuffersX(ScarlettCommandList* self, UINT first, UINT count,
                                                      const D3D12_VERTEX_BUFFER_VIEW* views);
    static void STDMETHODCALLTYPE SetDescriptorHeapsX(ScarlettCommandList* self, UINT count, void* const* heaps);
    HRESULT PrepareFrameWrites(UINT_PTR address);
    static void STDMETHODCALLTYPE WriteFrameMarkerX(ScarlettCommandList* self, UINT_PTR address, UINT32 value,
                                                   UINT mode, UINT flags);
    static void STDMETHODCALLTYPE WriteCompletionX(ScarlettCommandList* self, UINT_PTR address, UINT event,
                                                   UINT64 value, UINT mode);
    static void STDMETHODCALLTYPE SetPrimitiveTopologyX(ScarlettCommandList* self, UINT topology);
    static void STDMETHODCALLTYPE WriteTimestampX(ScarlettCommandList* self, UINT_PTR address,
                                                  UINT64 word1, UINT64 word2, UINT selector);

    template<class Record>
    void RecordStartupClear(D3D12_DESCRIPTOR_HEAP_TYPE type, UINT slot, void* caller, SIZE_T handle,
                            const char* label, Record&& record)
    {
        if (FAILED(recordingStatus)) {
            return;
        }
        HRESULT hr = DXGI_ERROR_UNSUPPORTED;
        if (!closed && descriptors) {
            // Resources marked on native creation start in COMMON and restore COMMON
            // after a clear or presentation copy. The kScarlettClearRestoreCommon tag
            // is cached per RTV/DSV slot in ScarlettDescriptorBridge to avoid per-clear
            // COM GetPrivateData() calls.
            hr = descriptors->WithClearViewRestoreCommon(type, handle, record);
        }
        if (FAILED(hr)) {
            RecordFailure(label, slot, caller, hr, handle, static_cast<UINT>(type));
        }
        static std::atomic<uint64_t> s_clearHandleTrace{0};
        if (pc_compat::ShouldSampleHotTrace(s_clearHandleTrace, FAILED(hr))) {
            pc_compat::Trace("[pc_compat] Scarlett %s handle=0x%llX -> 0x%08lX", label, handle, static_cast<DWORD>(hr));
        }
    }

    static void STDMETHODCALLTYPE ClearRenderTargetX(ScarlettCommandList* self, SIZE_T target, const float* color,
                                                      UINT rectCount, const D3D12_RECT* rects);
    static void STDMETHODCALLTYPE ClearDepthStencilX(ScarlettCommandList* self, SIZE_T target, D3D12_CLEAR_FLAGS flags,
                                                      float depth, UINT8 stencil, UINT rectCount, const D3D12_RECT* rects);
    static void STDMETHODCALLTYPE SetShadingRateX(ScarlettCommandList* self, UINT rate, const UINT* combinerArgs);
    static void STDMETHODCALLTYPE CopyBufferRegionX(
        ScarlettCommandList* self, ID3D12Resource* dest, UINT64 destOffset,
        ID3D12Resource* source, UINT64 sourceOffset, UINT64 bytes);
    static void STDMETHODCALLTYPE CopyTextureRegionX(
        ScarlettCommandList* self, const D3D12_TEXTURE_COPY_LOCATION* dest, UINT dstX, UINT dstY, UINT dstZ,
        const D3D12_TEXTURE_COPY_LOCATION* source, const D3D12_BOX* sourceBox);
    static void STDMETHODCALLTYPE CopyResourceX(
        ScarlettCommandList* self, ID3D12Resource* dest, ID3D12Resource* source);
    static void STDMETHODCALLTYPE CopyTextureRegionFlagsX(
        ScarlettCommandList* self, const D3D12_TEXTURE_COPY_LOCATION* dest, UINT dstX, UINT dstY, UINT dstZ,
        const D3D12_TEXTURE_COPY_LOCATION* source, const D3D12_BOX* sourceBox, UINT flags);
    static void STDMETHODCALLTYPE CopyResourceFlagsX(
        ScarlettCommandList* self, ID3D12Resource* dest, ID3D12Resource* source, UINT flags);
    static void STDMETHODCALLTYPE ResolveSubresourceX(
        ScarlettCommandList* self, ID3D12Resource* dest, UINT destSubresource,
        ID3D12Resource* source, UINT sourceSubresource, DXGI_FORMAT format);
    static void STDMETHODCALLTYPE ResourceBarrierX(
        ScarlettCommandList* self, UINT numBarriers, const D3D12_RESOURCE_BARRIER* barriers);
    static void STDMETHODCALLTYPE CopyMemoryToMemoryX(
        ScarlettCommandList* self, UINT64 dstAddress, UINT64 srcAddress, UINT64 sizeInBytes, UINT flags);

    // Scarlett ID3D12GraphicsCommandList7::Barrier (Enhanced Barriers) lives at vtable +0x490.
    struct ScarlettBarrierGroup {
        UINT32 type;
        UINT32 numBarriers;
        const void* barriers;
    };
    static_assert(sizeof(ScarlettBarrierGroup) == 16);

    static void STDMETHODCALLTYPE BarrierX(
        ScarlettCommandList* self, UINT32 numBarrierGroups, const void* barrierGroups);


};

static_assert(std::is_standard_layout_v<ScarlettCommandList>);
static_assert(offsetof(ScarlettCommandList, stream) == 0);
bool IsScarlettStandardCommandListIid(REFIID iid) noexcept;
const FARPROC* GetScarlettCommandListVTable(bool graphicsBinding, bool computeBinding, bool standardView) noexcept;
bool IsScarlettCommandListVTable(const void* vtable) noexcept;
void ApplyInitialPipelineState(
    ScarlettCommandList* self,
    D3D12_COMMAND_LIST_TYPE listType,
    ID3D12PipelineState* initialState) noexcept;

// ---------------------------------------------------------------------------
// 6. ScarlettDescriptorHeap
// ---------------------------------------------------------------------------

struct ScarlettDescriptorHeap {
    ScarlettDescriptorHeap(const FARPROC* table, ComPtr<ID3D12DescriptorHeap> native, SIZE_T cpuStart,
        std::shared_ptr<void> mirrorLifetime = {},
        std::shared_ptr<pc_compat::ScarlettDescriptorBridge> descriptorBridge = {},
        std::unique_ptr<pc_compat::ScarlettDescriptorBridge::Heap> translatedHeap = {},
        IUnknown* parentDevice = nullptr) noexcept;

    const FARPROC* vtable;
    ComPtr<IUnknown> guestDevice;
    ComPtr<ID3D12DescriptorHeap> desktop;
    SIZE_T placedTitleCpuStart = 0;
    std::atomic<ULONG> refs{1};
    // Declared before bridge/translated so the bridge unregisters cpuRanges_[0]
    // before the synthetic CPU staging mirror memory is released.
    std::shared_ptr<void> syntheticMirrorLifetime;
    std::shared_ptr<pc_compat::ScarlettDescriptorBridge> bridge;
    std::unique_ptr<pc_compat::ScarlettDescriptorBridge::Heap> translated;
    pc_compat::ScarlettObjectPrivateData privateData;

    ID3D12DescriptorHeap* Visible() const
    {
        if (translated) {
            return translated->NativeVisibleHeap();
        }
        return desktop->GetDesc().Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE ? desktop.Get() : nullptr;
    }

    ID3D12DescriptorHeap* NativeHeap() const noexcept
    {
        if (desktop) {
            return desktop.Get();
        }
        return translated ? translated->NativeVisibleHeap() : nullptr;
    }

    static HRESULT STDMETHODCALLTYPE QueryInterface(ScarlettDescriptorHeap* self, REFIID iid, void** out);
    static ULONG STDMETHODCALLTYPE AddRef(ScarlettDescriptorHeap* self);
    static ULONG STDMETHODCALLTYPE Release(ScarlettDescriptorHeap* self);
    static HRESULT STDMETHODCALLTYPE GetPrivateData(ScarlettDescriptorHeap* self, REFGUID guid, UINT* pDataSize, void* pData);
    static HRESULT STDMETHODCALLTYPE SetPrivateData(ScarlettDescriptorHeap* self, REFGUID guid, UINT dataSize, const void* pData);
    static HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(ScarlettDescriptorHeap* self, REFGUID guid, const IUnknown* pData);
    static HRESULT STDMETHODCALLTYPE SetName(ScarlettDescriptorHeap* self, LPCWSTR name);
    static HRESULT STDMETHODCALLTYPE GetDevice(ScarlettDescriptorHeap* self, REFIID iid, void** out);
    static D3D12_DESCRIPTOR_HEAP_DESC* STDMETHODCALLTYPE GetDesc(
        ScarlettDescriptorHeap* self, D3D12_DESCRIPTOR_HEAP_DESC* outDesc);
    static SIZE_T STDMETHODCALLTYPE CpuStart(ScarlettDescriptorHeap* self);
    static UINT64 STDMETHODCALLTYPE GpuStart(ScarlettDescriptorHeap* self);
    static UINT STDMETHODCALLTYPE GetSamplerBorderColorTableX(ScarlettDescriptorHeap* self) noexcept;
};

static_assert(std::is_standard_layout_v<ScarlettDescriptorHeap>);
const FARPROC* GetScarlettDescriptorHeapVTable() noexcept;

// Convert Xbox/Desktop D3D12_BARRIER_LAYOUT (Enhanced Barriers, used by
// ID3D12Device10::CreateCommittedResource3 at 0x3F8 and
// ID3D12Device11::CreatePlacedResourceX1 at 0x428) to an equivalent legacy
// D3D12_RESOURCE_STATES bitmask. Normalizes Xbox tail layouts (30/31/32) first.
inline constexpr D3D12_RESOURCE_STATES BarrierLayoutToLegacyResourceState(
    D3D12_BARRIER_LAYOUT rawLayout) noexcept
{
    const D3D12_BARRIER_LAYOUT layout =
        pc_compat::TranslateScarlettBarrierLayoutToDesktop(rawLayout);
    switch (layout) {
    case D3D12_BARRIER_LAYOUT_UNDEFINED:
    case D3D12_BARRIER_LAYOUT_COMMON:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON:
    case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON:
        return D3D12_RESOURCE_STATE_COMMON;
    case D3D12_BARRIER_LAYOUT_GENERIC_READ:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ:
    case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_GENERIC_READ:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ_COMPUTE_QUEUE_ACCESSIBLE:
        return D3D12_RESOURCE_STATE_GENERIC_READ;
    case D3D12_BARRIER_LAYOUT_RENDER_TARGET:
        return D3D12_RESOURCE_STATE_RENDER_TARGET;
    case D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS:
    case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS:
        return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE:
        return D3D12_RESOURCE_STATE_DEPTH_WRITE;
    case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ:
        return D3D12_RESOURCE_STATE_DEPTH_READ;
    case D3D12_BARRIER_LAYOUT_SHADER_RESOURCE:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE:
        return D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_SHADER_RESOURCE:
        return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    case D3D12_BARRIER_LAYOUT_COPY_SOURCE:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_SOURCE:
    case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_SOURCE:
        return D3D12_RESOURCE_STATE_COPY_SOURCE;
    case D3D12_BARRIER_LAYOUT_COPY_DEST:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST:
    case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_DEST:
        return D3D12_RESOURCE_STATE_COPY_DEST;
    case D3D12_BARRIER_LAYOUT_RESOLVE_SOURCE:
        return D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
    case D3D12_BARRIER_LAYOUT_RESOLVE_DEST:
        return D3D12_RESOURCE_STATE_RESOLVE_DEST;
    case D3D12_BARRIER_LAYOUT_SHADING_RATE_SOURCE:
        return D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE;
    case D3D12_BARRIER_LAYOUT_VIDEO_DECODE_READ:
        return D3D12_RESOURCE_STATE_VIDEO_DECODE_READ;
    case D3D12_BARRIER_LAYOUT_VIDEO_DECODE_WRITE:
        return D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE;
    case D3D12_BARRIER_LAYOUT_VIDEO_PROCESS_READ:
        return D3D12_RESOURCE_STATE_VIDEO_PROCESS_READ;
    case D3D12_BARRIER_LAYOUT_VIDEO_PROCESS_WRITE:
        return D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE;
    case D3D12_BARRIER_LAYOUT_VIDEO_ENCODE_READ:
        return D3D12_RESOURCE_STATE_VIDEO_ENCODE_READ;
    case D3D12_BARRIER_LAYOUT_VIDEO_ENCODE_WRITE:
        return D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE;
    default:
        return D3D12_RESOURCE_STATE_COMMON;
    }
}

// ---------------------------------------------------------------------------
// 7. ScarlettDevice & Desktop Forwarding Templates
// ---------------------------------------------------------------------------

// Lifetime-safe indirection owned via shared_ptr<void> by ScarlettResourceDestroyHook
// so ~ScarlettResource() and device callbacks can never dangle even during device teardown.
// Tracks live native Desktop buffer GPU VA intervals [gpuVa, gpuVa + widthBytes)
// separately from ScarlettResourceAddressRegistry so UMA CPU-memory refresh paths
// never mistake Desktop GPU VAs for readable CPU UMA memory.
class NativeBufferGpuVaIndex final {
public:
    struct Entry {
        D3D12_GPU_VIRTUAL_ADDRESS begin = 0ull;
        D3D12_GPU_VIRTUAL_ADDRESS end = 0ull;
        ID3D12Resource* resource = nullptr;
    };

    NativeBufferGpuVaIndex() noexcept = default;
    NativeBufferGpuVaIndex(const NativeBufferGpuVaIndex&) = delete;
    NativeBufferGpuVaIndex& operator=(const NativeBufferGpuVaIndex&) = delete;

    void Register(ID3D12Resource* resource, D3D12_GPU_VIRTUAL_ADDRESS gpuVa, UINT64 widthBytes) noexcept
    {
        if (!resource || gpuVa == 0ull || widthBytes == 0ull || widthBytes > UINT64_MAX - gpuVa) {
            return;
        }
        const D3D12_GPU_VIRTUAL_ADDRESS end = gpuVa + widthBytes;
        AcquireSRWLockExclusive(&lock_);
        try {
            const auto oldIt = byResource_.find(resource);
            if (oldIt != byResource_.end()) {
                EraseSortedLocked(oldIt->second, resource);
                byResource_.erase(oldIt);
            }
            auto pos = std::lower_bound(
                entries_.begin(), entries_.end(), gpuVa,
                [](const Entry& e, D3D12_GPU_VIRTUAL_ADDRESS addr) noexcept { return e.begin < addr; });
            entries_.insert(pos, Entry{gpuVa, end, resource});
            byResource_[resource] = gpuVa;
            count_.store(entries_.size(), std::memory_order_release);
        } catch (...) {
            // Best-effort: keep index consistent on allocation failure.
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    void Unregister(ID3D12Resource* resource) noexcept
    {
        if (!resource || count_.load(std::memory_order_acquire) == 0u) {
            return;
        }
        AcquireSRWLockExclusive(&lock_);
        const auto it = byResource_.find(resource);
        if (it != byResource_.end()) {
            EraseSortedLocked(it->second, resource);
            byResource_.erase(it);
            count_.store(entries_.size(), std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    [[nodiscard]] bool TryResolve(D3D12_GPU_VIRTUAL_ADDRESS gpuVa, UINT64& outRemainingBytes) const noexcept
    {
        outRemainingBytes = 0ull;
        if (gpuVa == 0ull || count_.load(std::memory_order_acquire) == 0u) {
            return false;
        }
        bool hit = false;
        AcquireSRWLockShared(&lock_);
        auto it = std::upper_bound(
            entries_.begin(), entries_.end(), gpuVa,
            [](D3D12_GPU_VIRTUAL_ADDRESS addr, const Entry& e) noexcept { return addr < e.begin; });
        while (it != entries_.begin()) {
            --it;
            if (gpuVa < it->end) {
                outRemainingBytes = it->end - gpuVa;
                hit = true;
                break;
            }
            if (gpuVa - it->begin > (1ull << 32)) {
                break;
            }
        }
        ReleaseSRWLockShared(&lock_);
        return hit;
    }

private:
    void EraseSortedLocked(D3D12_GPU_VIRTUAL_ADDRESS begin, ID3D12Resource* resource) noexcept
    {
        auto it = std::lower_bound(
            entries_.begin(), entries_.end(), begin,
            [](const Entry& e, D3D12_GPU_VIRTUAL_ADDRESS addr) noexcept { return e.begin < addr; });
        while (it != entries_.end() && it->begin == begin) {
            if (it->resource == resource) {
                entries_.erase(it);
                return;
            }
            ++it;
        }
    }

    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    std::atomic<size_t> count_{0u};
    std::vector<Entry> entries_;
    std::unordered_map<ID3D12Resource*, D3D12_GPU_VIRTUAL_ADDRESS> byResource_;
};

struct ResourceLifecycleState {
    ResourceLifecycleState() noexcept;
    ResourceLifecycleState(ID3D12Device& device,
        const std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry>& registry);
    ~ResourceLifecycleState() noexcept;
    ResourceLifecycleState(const ResourceLifecycleState&) = delete;
    ResourceLifecycleState& operator=(const ResourceLifecycleState&) = delete;

    std::weak_ptr<pc_compat::ScarlettVramBudget> vramBudget;
    std::weak_ptr<pc_compat::ScarlettDescriptorBridge> descriptors;
    std::weak_ptr<ActivePassSharedState> activePassShared;
    std::weak_ptr<pc_compat::ScarlettSrvBackingResolver> srvBacking;
    std::weak_ptr<pc_compat::ScarlettTranslatedPageDirectory> translatedPageDirectory;
    NativeBufferGpuVaIndex nativeBufferGpuVas;
    std::unique_ptr<pc_compat::ColdWritableBufferFamilies> writableBufferFamilies;
};

bool IsTranslatedBvhRaytracingEnabled() noexcept;
bool EnsureHeapRegisteredWithPageDirectory(
    pc_compat::ScarlettTranslatedPageDirectory* dir,
    pc_compat::ScarlettDescriptorBridge* descriptors,
    ID3D12DescriptorHeap* visibleHeap) noexcept;

namespace device_detail {

struct NativeDevicePsoState;

// One lease per Scarlett wrapper (or wrapper under construction). Several
// wrappers can share caches when D3D12 returns the same native COM identity.
class NativeDeviceCacheLease final {
public:
    NativeDeviceCacheLease() noexcept = default;
    NativeDeviceCacheLease(NativeDeviceCacheLease&& other) noexcept;
    ~NativeDeviceCacheLease();

    NativeDeviceCacheLease(const NativeDeviceCacheLease&) = delete;
    NativeDeviceCacheLease& operator=(const NativeDeviceCacheLease&) = delete;

    HRESULT Acquire(ComPtr<ID3D12Device>& device) noexcept;
    void Reset() noexcept;
    std::shared_ptr<NativeDevicePsoState> GetPsoState() const;

private:
    IUnknown* identity_ = nullptr;
};

} // namespace device_detail

// Scarlett 0x00020004 uses the ID3D12Device11 GUID with a different vtable ABI.
// In particular, the heap and allocation queries put the result buffer first.
struct ScarlettDevice {
    const FARPROC* vtable;
    // GDKX 261000 ID3D12Device inline header layout:
    //   +0x00 m_pFunction (vtable)
    //   +0x08 IGraphicsUnknown flags (4B)
    //   +0x0C IGraphicsUnknown m_RefCount (4B)
    //   +0x10 m_NullConstantBufferAddress (UINT64)
    //   +0x18 m_OutOfLineFlags (UINT8, 0x1 = OutOfLineFlags_Common forces vtable path)
    //   +0x19..+0x57 union m_Reserved[16] padding (63B)
    ULONG gdkxHeaderFlags{0u};
    std::atomic<ULONG> refs{1u};
    UINT64 gdkxNullConstantBufferAddress{0ull};
    UINT8 gdkxOutOfLineFlags{0x1u};
    UINT8 gdkxReservedPad[63]{};
    ComPtr<ID3D12Device> desktop;
    // Destroy after the wrapper's members and before releasing desktop.
    device_detail::NativeDeviceCacheLease nativeCacheLease;
    std::shared_ptr<pc_compat::ScarlettFrameTiming> frameTiming;
    std::shared_ptr<pc_compat::ScarlettDescriptorBridge> descriptors;
    std::shared_ptr<pipeline_binding::GraphicsPipelineRegistry> pipelineRegistry;
    std::shared_ptr<pc_compat::scarlett_compute::ComputePipelineRegistry> computeRegistry;
    std::shared_ptr<pc_compat::scarlett_compute::RootSignatureCatalog> rootSignatureCatalog;
    std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry> resourceRegistry;
    std::shared_ptr<pc_compat::ScarlettUmaUploader> umaUploader;
    std::shared_ptr<pc_compat::ScarlettAddressRangeTable> addressRanges;
    std::shared_ptr<pc_compat::ScarlettSrvBackingResolver> srvBacking;
    std::shared_ptr<ActivePassSharedState> activePassShared;
    CachedDeviceFeatures cachedFeatures{};
    std::shared_ptr<pc_compat::ScarlettVramBudget> vramBudget;
    std::shared_ptr<ResourceLifecycleState> lifecycleState;
    std::shared_ptr<pc_compat::ScarlettIndirectClampPass> indirectClampPass;
    // Keep the primed static sampler table alive for this device.
    std::vector<ComPtr<ID3D12RootSignature>> primedStaticSamplerRoots;

    static HRESULT STDMETHODCALLTYPE CreateFenceX(ScarlettDevice* self, UINT64 initial, D3D12_FENCE_FLAGS flags,
                                                  REFIID iid, void** out);
    static UINT STDMETHODCALLTYPE GetDescriptorIncrementX(ScarlettDevice* self, D3D12_DESCRIPTOR_HEAP_TYPE type);
    static HRESULT STDMETHODCALLTYPE QueryInterface(void* device, REFIID iid, void** out);
    static ULONG STDMETHODCALLTYPE AddRef(void* device);
    static ULONG STDMETHODCALLTYPE Release(void* device);
    static D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE GetResourceAllocationInfo(
        D3D12_RESOURCE_ALLOCATION_INFO* out, void* device, UINT visibleMask,
        UINT count, const D3D12_RESOURCE_DESC* descs);
    static D3D12_HEAP_PROPERTIES* STDMETHODCALLTYPE GetCustomHeapProperties(
        D3D12_HEAP_PROPERTIES* out, void* device, UINT nodeMask, D3D12_HEAP_TYPE type);
    static D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE GetResourceAllocationInfoX(
        D3D12_RESOURCE_ALLOCATION_INFO* out, void* device, UINT visibleMask,
        UINT count, const D3D12_RESOURCE_DESC1* descs, D3D12_RESOURCE_ALLOCATION_INFO1* details);
    static LUID STDMETHODCALLTYPE GetAdapterLuid(ScarlettDevice* self) noexcept;
    static HRESULT STDMETHODCALLTYPE CreateCommandQueue(
        ScarlettDevice* self, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE CreateCommandQueueX(
        void* device, const ScarlettCommandQueueDesc* desc, REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE CreateDescriptorHeap(
        ScarlettDevice* self, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE CreateCommandAllocator(
        ScarlettDevice* self, D3D12_COMMAND_LIST_TYPE type, REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE CreateCommandList(
        ScarlettDevice* self, UINT nodeMask, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* allocator,
        ID3D12PipelineState* initialState, REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE CreateCommandListX(
        void* device, const ScarlettCommandListDesc* desc, ID3D12CommandAllocator* allocator,
        ID3D12PipelineState* initialState, REFIID iid, void** out);
    static void FormatComputeHashHex(bool hasHash, const std::array<unsigned char, 16>& hash, char (&out)[33]) noexcept;
    static HRESULT RegisterComputePipelineObject(
        ScarlettDevice* self,
        void* createdObj,
        ID3D12RootSignature* root,
        bool pendingTranslation,
        bool hasSynthesizedRoot,
        const pc_compat::ComputeShaderInspection* inspection,
        UINT creationSlot,
        ID3D12RootSignature* translatedRoot = nullptr,
        std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedComputePlan> translatedPlan = {},
        ID3D12PipelineState* nativePipelineOverride = nullptr,
        bool unavailableTranslation = false) noexcept;
    static ID3D12PipelineState* UnwrapComputePipelineProxy(ID3D12PipelineState* pipeline) noexcept;
    static bool TryUnwrapComputePageable(ID3D12Pageable* object, ID3D12Pageable*& outNative) noexcept;
    static HRESULT STDMETHODCALLTYPE CreateComputePipelineState(
        ScarlettDevice* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE CreateComputePipelineStateX(
        ScarlettDevice* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
        UINT numExtendedDescs, const void* extendedDescs, REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE DeserializeComputePipelineStateX(
        ScarlettDevice* self, ID3D12RootSignature* const* desc, REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE SetFrameIntervalX(ScarlettDevice* self, IDXGIOutput* output,
                                                        UINT intervalUs, UINT period, UINT flags);
    static HRESULT STDMETHODCALLTYPE ScheduleFrameEventX(ScarlettDevice* self, UINT event, UINT offsetUs,
                                                        const void* parameters, UINT flags);
    static HRESULT STDMETHODCALLTYPE CreateCommandSignature(
        ScarlettDevice* self, const D3D12_COMMAND_SIGNATURE_DESC* desc, ID3D12RootSignature* root,
        REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE WaitFrameEventX(ScarlettDevice* self, UINT event, UINT timeoutMs,
                                                    const void* parameters, UINT flags, UINT64* token);
    static HRESULT STDMETHODCALLTYPE GetFrameStatisticsX(ScarlettDevice* self, UINT64 frameToken, UINT eventMask,
                                                     UINT* pInOutCount,
                                                     pc_compat::ScarlettFrameStatistics* pOutEvents);
    static UINT64 ComputeResourceBackingBytes(ID3D12Device& desktop, const D3D12_RESOURCE_DESC& requested,
                                              const D3D12_RESOURCE_DESC& native) noexcept;
    static void OnScarlettResourceDestroyed(void* ctx, ID3D12Resource* nativeRes,
                                            const pc_compat::ScarlettResourceRetirement& retirement) noexcept;
    static void OnScarlettLazyResourceDestroyed(void* ctx, pc_compat::ScarlettResource* self,
                                                UINT64 lazyDeferredBytes) noexcept;
    static HRESULT WrapScarlettResource(ScarlettDevice* self, ID3D12Resource* native, const void* titleAddress,
                                        UINT64 backingBytes, REFIID iid, void** out,
                                        const D3D12_RESOURCE_DESC* scarlettDesc = nullptr,
                                        bool isDefaultHeap = true,
                                        pc_compat::ScarlettResourceDestroyHook destroyHook = {},
                                        UINT64 nativeAllocationBytes = 0ull,
                                        bool nativeAllocationL1 = false,
                                        bool* outWrapped = nullptr) noexcept;
    static HRESULT CreateUmaResource(void* device, const void* titleAddress, const D3D12_RESOURCE_DESC* desc,
                                     REFIID iid, void** out, const char* sourceTag,
                                     const D3D12_HEAP_PROPERTIES* properties = nullptr,
                                     const D3D12_CLEAR_VALUE* clear = nullptr);
    static HRESULT STDMETHODCALLTYPE CreateCommittedResourceX(
        void* device, const D3D12_HEAP_PROPERTIES* properties, UINT flags, const D3D12_RESOURCE_DESC* desc,
        UINT state, const D3D12_CLEAR_VALUE* clear, const void* extra1, UINT extraCount, const void* extra2,
        REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE CreateSharedHandle(
        ScarlettDevice* self, ID3D12DeviceChild* object, const SECURITY_ATTRIBUTES* attributes,
        DWORD access, LPCWSTR name, HANDLE* handle);
    static HRESULT STDMETHODCALLTYPE MakeResident(
        ScarlettDevice* self, UINT count, ID3D12Pageable* const* objects);
    static HRESULT STDMETHODCALLTYPE Evict(
        ScarlettDevice* self, UINT count, ID3D12Pageable* const* objects);
    static void STDMETHODCALLTYPE WriteShaderResourceViewX(
        ScarlettDevice* self, const void* resourceInfo, const void* viewInfo, SIZE_T destination);
    static void STDMETHODCALLTYPE WriteUnorderedAccessViewX(
        ScarlettDevice* self, const void* resourceInfo, const void* viewInfo, SIZE_T destination);
    static void STDMETHODCALLTYPE WriteSamplerX(ScarlettDevice* self, const void* sampler, SIZE_T destination);
    static void STDMETHODCALLTYPE FlushDescriptorWritesX(ScarlettDevice* self, UINT count, SIZE_T destination,
                                                         UINT64 source, UINT type);
    static HRESULT STDMETHODCALLTYPE RegisterPagePoolX(ScarlettDevice* self, UINT64 address, UINT pages, HANDLE* out);
    static HRESULT STDMETHODCALLTYPE UnregisterPagePoolX(ScarlettDevice* self, HANDLE handle);
    static HRESULT STDMETHODCALLTYPE CreateRootSignature(
        ScarlettDevice* self, UINT nodeMask, const void* blob, SIZE_T blobBytes, REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE CreateDerivedGraphicsPipelineX(
        ScarlettDevice* self, const void* base, UINT count, const void* overrides, REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE CreateGraphicsStreamX(
        ScarlettDevice* self, const D3D12_PIPELINE_STATE_STREAM_DESC* stream, REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE DeserializeGraphicsPipelineStateX(
        ScarlettDevice* self, const void* desc, REFIID iid, void** out);

};

static_assert(std::is_standard_layout_v<ScarlettDevice>);
static_assert(sizeof(FARPROC) == 8);

template<auto Method>
struct ScarlettForward;

template<typename Interface, typename Result, typename... Args,
         Result (STDMETHODCALLTYPE Interface::*Method)(Args...)>
struct ScarlettForward<Method> {
    template<typename T>
    static T UnwrapForwardArg(T value) noexcept
    {
        if constexpr (std::is_same_v<T, ID3D12Resource*>) {
            return pc_compat::ScarlettResource::Unwrap(value);
        } else {
            return value;
        }
    }

    static Result STDMETHODCALLTYPE Call(ScarlettDevice* self, Args... args)
    {
        return ((*self->desktop.Get()).*Method)(UnwrapForwardArg(args)...);
    }

    template<auto Translate>
    static void STDMETHODCALLTYPE Write(ScarlettDevice* self, Args... args)
    {
        if (self->descriptors) {
            if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CreateConstantBufferView)>) {
                const auto handleCbv = [self](const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                                              D3D12_CPU_DESCRIPTOR_HANDLE dest) {
                    auto& phase = GetPhaseProfileCounters();
                    ScopedPhaseTimer cbvTimer(phase.cbvStageTicks, &phase.cbvStageCount);
                    D3D12_CONSTANT_BUFFER_VIEW_DESC snapshot{};
                    const bool readable = desc && pc_compat::detail::SehCopyCurrentProcessMemory(
                                                      &snapshot, desc, sizeof(snapshot));
                    // Scarlett titles create a null CBV by passing
                    // a zeroed {0, 0} descriptor; Desktop D3D12 uses nullptr for null CBVs.
                    const bool isZeroNullCbvDesc = readable &&
                                                   snapshot.BufferLocation == 0u && snapshot.SizeInBytes == 0u;
                    HRESULT hr = E_INVALIDARG;
                    if (desc && !readable) {
                        self->descriptors->Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
                    } else if (readable && snapshot.BufferLocation != 0u) {
                        // Check live native Desktop buffer GPU VAs BEFORE probing CPU UMA memory.
                        // Non-UMA UPLOAD/DEFAULT/in-place buffers expose real Desktop GPU VAs that
                        // must not be SEH-probed as CPU pointers (which fails or collides with RAM).
                        UINT64 nativeRemainingBytes = 0ull;
                        const bool isNativeBufferGpuVa =
                            self->lifecycleState &&
                            self->lifecycleState->nativeBufferGpuVas.TryResolve(
                                snapshot.BufferLocation, nativeRemainingBytes);
                        if (isNativeBufferGpuVa && (snapshot.BufferLocation & 255ull) == 0ull) {
                            UINT64 aligned64 = (static_cast<UINT64>(snapshot.SizeInBytes) + 255ull) & ~255ull;
                            if (aligned64 == 0ull) {
                                aligned64 = 256ull;
                            }
                            if (aligned64 > 65536ull) {
                                aligned64 = 65536ull;
                            }
                            const UINT64 remAligned = nativeRemainingBytes & ~255ull;
                            if (remAligned >= 256ull && aligned64 > remAligned) {
                                aligned64 = remAligned;
                            }
                            const D3D12_CONSTANT_BUFFER_VIEW_DESC nativeDesc{
                                snapshot.BufferLocation, static_cast<UINT>(aligned64)};
                            hr = self->descriptors->CreateConstantBufferView(&nativeDesc, dest);
                        } else {
                        // Stage readable title UMA constant buffers (including Xbox 16B/64B-aligned
                        // sizes such as 96B/128B/480B) into a 256B-aligned Desktop UPLOAD ring.
                        D3D12_CONSTANT_BUFFER_VIEW_DESC stagedDesc{};
                        pc_compat::ScarlettDescriptorBridge::CbvSnapshotPtr cbvSnapshot;
                        if (self->srvBacking) {
                            hr = self->srvBacking->StageConstantBufferView(
                                snapshot.BufferLocation, snapshot.SizeInBytes, stagedDesc, cbvSnapshot);
                        } else {
                            hr = E_NOINTERFACE;
                        }
                        if (SUCCEEDED(hr)) {
                            hr = self->descriptors->CreateConstantBufferView(
                                &stagedDesc, dest, snapshot.BufferLocation, snapshot.SizeInBytes, std::move(cbvSnapshot));
                        }
                        if (SUCCEEDED(hr)) {
                            static std::atomic<UINT64> cbvOkCount{0};
                            UINT64 okSample = 0;
                            if (ShouldSampleTrace(cbvOkCount, okSample)) {
                                pc_compat::Trace("[pc_compat] Scarlett staged CBV ok dest=0x%llX src=0x%llX "
                                                 "srcSize=%u alignedSize=%u (sample=%llu)",
                                                 static_cast<unsigned long long>(dest.ptr),
                                                 static_cast<unsigned long long>(snapshot.BufferLocation),
                                                 snapshot.SizeInBytes, stagedDesc.SizeInBytes,
                                                 static_cast<unsigned long long>(okSample));
                            }
                        } else {
                            self->descriptors->Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
                        }
                        }
                    } else {
                        const D3D12_CONSTANT_BUFFER_VIEW_DESC* effectiveDesc =
                            (!desc || isZeroNullCbvDesc) ? nullptr : &snapshot;
                        hr = self->descriptors->CreateConstantBufferView(effectiveDesc, dest);
                    }
                    if (FAILED(hr)) {
                        static std::atomic<UINT> failCount{0};
                        const UINT sample = failCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        if (sample <= 16u) {
                            pc_compat::Trace("[pc_compat] Scarlett typed descriptor op=CreateConstantBufferView "
                                             "dest=0x%llX desc=%p readable=%u loc=0x%llX size=%u -> 0x%08lX (sample %u/16)",
                                             static_cast<unsigned long long>(dest.ptr), desc, readable ? 1u : 0u,
                                             static_cast<unsigned long long>(snapshot.BufferLocation),
                                             snapshot.SizeInBytes, static_cast<DWORD>(hr), sample);
                        }
                    }
                };
                handleCbv(args...);
            } else if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CreateSampler)>) {
                const HRESULT hr = ((*self->descriptors).*Translate)(args...);
                if (FAILED(hr)) {
                    const auto logSampler = [hr](const D3D12_SAMPLER_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
                        static std::atomic<UINT> failCount{0};
                        const UINT sample = failCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        if (sample <= 16u) {
                            D3D12_SAMPLER_DESC snapshot{};
                            const bool readable = desc && FastSehCopyCurrentProcessMemory(
                                                              &snapshot, desc, sizeof(snapshot));
                            pc_compat::Trace("[pc_compat] Scarlett typed descriptor op=CreateSampler "
                                             "dest=0x%llX desc=%p readable=%u filter=%u -> 0x%08lX (sample %u/16)",
                                             static_cast<unsigned long long>(dest.ptr), desc, readable ? 1u : 0u,
                                             static_cast<UINT>(snapshot.Filter), static_cast<DWORD>(hr), sample);
                        }
                    };
                    logSampler(args...);
                }
            } else if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CopyDescriptors)>) {
                HRESULT hr = E_FAIL;
                {
                    auto& phase = GetPhaseProfileCounters();
                    ScopedPhaseTimer copyTimer(phase.copyDescTicks, &phase.copyDescCount);
                    hr = ((*self->descriptors).*Translate)(args...);
                }
                if (FAILED(hr)) {
                    const auto logCopy = [hr](UINT destCount, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*,
                                              UINT sourceCount, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*,
                                              D3D12_DESCRIPTOR_HEAP_TYPE type) {
                        static std::atomic<UINT> failCount{0};
                        const UINT sample = failCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        if (sample <= 16u) {
                            pc_compat::Trace("[pc_compat] Scarlett typed descriptor op=CopyDescriptors "
                                             "destRanges=%u srcRanges=%u type=%u -> 0x%08lX (sample %u/16)",
                                             destCount, sourceCount, static_cast<UINT>(type),
                                             static_cast<DWORD>(hr), sample);
                        }
                    };
                    logCopy(args...);
                }
            } else if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CopyDescriptorsSimple)>) {
                const auto callCopySimple = [self](UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                                   D3D12_CPU_DESCRIPTOR_HANDLE src,
                                                   D3D12_DESCRIPTOR_HEAP_TYPE type) -> HRESULT {
                    auto& phase = GetPhaseProfileCounters();
                    ScopedPhaseTimer copyTimer(phase.copyDescTicks, &phase.copyDescCount);
                    return self->descriptors->CopyDescriptorsSimpleWithRawFallback(
                        count, dest, src, type, true);
                };
                const HRESULT hr = callCopySimple(args...);
                if (FAILED(hr)) {
                    const auto logCopySimple = [hr](UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                                    D3D12_CPU_DESCRIPTOR_HANDLE src,
                                                    D3D12_DESCRIPTOR_HEAP_TYPE type) {
                        static std::atomic<UINT> failCount{0};
                        const UINT sample = failCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        if (sample <= 16u) {
                            pc_compat::Trace("[pc_compat] Scarlett typed descriptor op=CopyDescriptorsSimple "
                                             "count=%u dest=0x%llX src=0x%llX type=%u -> 0x%08lX (sample %u/16)",
                                             count, static_cast<unsigned long long>(dest.ptr),
                                             static_cast<unsigned long long>(src.ptr),
                                             static_cast<UINT>(type), static_cast<DWORD>(hr), sample);
                        }
                    };
                    logCopySimple(args...);
                }
            } else {
                const HRESULT hr = ((*self->descriptors).*Translate)(args...);
                if (FAILED(hr)) {
                    static std::atomic<UINT> failCount{0};
                    const UINT sample = failCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
                    if (sample <= 16u) {
                        pc_compat::Trace("[pc_compat] Scarlett typed descriptor operation -> 0x%08lX (sample %u/16)",
                                         static_cast<DWORD>(hr), sample);
                    }
                }
            }
        }
    }
};

template<auto Method>
FARPROC ScarlettEntry() noexcept
{
    return std::bit_cast<FARPROC>(&ScarlettForward<Method>::Call);
}

template<auto Method, auto Translate>
FARPROC ScarlettDescriptorEntry() noexcept
{
    return std::bit_cast<FARPROC>(&ScarlettForward<Method>::template Write<Translate>);
}

const FARPROC* GetScarlettDeviceVTable() noexcept;
void GetTranslatedIndirectTelemetrySnapshot(
    UINT64& indDraw, UINT64& indIdx, UINT64& indDisp, UINT64& indMesh, UINT64& indSkip) noexcept;

} // namespace pc_compat::d3d12_internal
