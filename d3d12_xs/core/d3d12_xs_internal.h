#pragma once

#include "../d3d12_xs_abi.h"
#include "../scarlett_attachment_binding.h"
#include "../scarlett_command_allocator.h"
#include "../scarlett_command_recording.h"
#include "../scarlett_command_stream.h"
#include "../scarlett_command_submission.h"
#include "../scarlett_compute_binding.h"
#include "../scarlett_compute_translation.h"
#include "../scarlett_descriptor_bridge.h"
#include "../scarlett_descriptor_reverse_map.h"
#include "../scarlett_diagnostic_pso_cache.h"
#include "../scarlett_display_allocator.h"
#include "../scarlett_fence.h"
#include "../scarlett_frame_timing.h"
#include "../scarlett_gpu_shared_memory.h"
#include "../scarlett_index_binding.h"
#include "../scarlett_vertex_binding.h"
#include "../material/scarlett_stream_parser.h"
#include "../scarlett_sha256.h"
#include "../scarlett_native_transfers.h"
#include "../../common/scarlett_native_unwrap.h"
#include "../scarlett_pipeline_binding.h"
#include "../scarlett_present.h"
#include "../scarlett_3d_frame_capture.h"
#include "../scarlett_recording_fallback.h"
#include "../scarlett_resource_bridge.h"
#include "../scarlett_resource_format_policy.h"
#include "../scarlett_resource_proxy.h"
#include "../scarlett_resource_registry.h"
#include "../scarlett_sampler_decode.h"
#include "../scarlett_srv_backing.h"
#include "../scarlett_srv_decode.h"
#include "../scarlett_timestamp_readback.h"
#include "../scarlett_uma_upload.h"
#include "../scarlett_vram_budget.h"
#include "../translated/translated_graphics_bridge.h"
#include "../translated/translated_indirect_clamp.h"
#include "../../debug_trace.h"
#include "../../xg_xs/xg_xs_abi.h"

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
#include <shared_mutex>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal {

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

// Separate buffer vs texture SRV invalidation epochs so unrelated texture
// streaming/eviction bumps never wipe static buffer or deferred-texture TLS caches.
inline std::atomic<UINT64> g_srvWriteBufInvalidateEpoch{1ull};
inline std::atomic<UINT64> g_srvWriteTexInvalidateEpoch{1ull};

inline bool ShouldBypassEnvVarCache() noexcept
{
    // Unit/integration test binaries (*_test.exe) toggle PC_COMPAT_D3D12_* env vars at runtime
    // via SetEnvironmentVariableW inside a single DLL load. In production processes, cache env
    // lookups to eliminate per-call GetEnvironmentVariableW PEB-lock contention.
    static const bool bypass = []() noexcept {
        wchar_t path[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (len < 9u || len >= MAX_PATH) {
            return false;
        }
        return _wcsicmp(path + (len - 9u), L"_test.exe") == 0;
    }();
    return bypass;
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
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_TRACE_ACTIVE_PASSES");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_MOCK_SLOT_258");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_MOCK_SLOT_470");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_DIAG_SLOT_258");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_MOCK_UNREGISTERED_PIPELINES");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_TRACE_ATTACHMENT_WRITES");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_TRACE_LIST_IDENTITY");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_GPU_PROBE");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_NATIVE_GRAPHICS_STREAM");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_DECLINE_1C8_CACHE");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_COMMAND_STREAM");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_NATIVE_TRANSFERS");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_COMPUTE_TRANSLATION");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_COMPUTE_PORTABLE_DXIL");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_DEBUG");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_DESCRIPTORS");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_PIPELINE_BINDING");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_DIAGNOSTIC_PSO_CACHE");
    PC_COMPAT_KNOWN_ENV_CASE(L"PC_COMPAT_D3D12_TRACE_PSO_CALLS");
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

inline bool TranslatedOnlyModeEnabledUncached() noexcept
{
    wchar_t value[2]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_TRANSLATED_ONLY", value, 2);
    if (len == 1 && value[0] == L'0') {
        return false;
    }
    return true;
}

inline bool TranslatedOnlyModeEnabled() noexcept
{
    if (ShouldBypassEnvVarCache()) {
        return TranslatedOnlyModeEnabledUncached();
    }
    static const bool cached = TranslatedOnlyModeEnabledUncached();
    return cached;
}

void RegisterTelemetryDescriptorBridge(const std::shared_ptr<pc_compat::ScarlettDescriptorBridge>& bridge) noexcept;
void FormatTranslatedRtvMismatchSummary(char* outBuf, size_t outBufSize) noexcept;

inline bool ActivePassRenderEnabledUncached() noexcept
{
    if (TranslatedOnlyModeEnabled()) {
        return false;
    }
    if (!ScarlettGraphicsMockEnabled()) {
        return false;
    }
    wchar_t value[2]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_ACTIVE_PASS_RENDER", value, 2);
    if (len == 1 && value[0] == L'0') {
        return false;
    }
    return len == 1 && value[0] == L'1';
}

inline bool ActivePassRenderEnabled() noexcept
{
    if (ShouldBypassEnvVarCache()) {
        return ActivePassRenderEnabledUncached();
    }
    static const bool cached = ActivePassRenderEnabledUncached();
    return cached;
}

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

// Standard-layout lazy heap box so ScarlettCommandList keeps std::is_standard_layout_v == true
// while exposing normal STL container syntax for non-standard-layout containers (unordered_map/set/deque).
template<class T>
struct StdLayoutBox {
    std::unique_ptr<T> ptr;

    T& Get()
    {
        if (!ptr) {
            ptr = std::make_unique<T>();
        }
        return *ptr;
    }
    operator T&() { return Get(); }
    void clear() noexcept { if (ptr) { ptr->clear(); } }
    bool empty() const noexcept { return !ptr || ptr->empty(); }
    size_t size() const noexcept { return ptr ? ptr->size() : 0u; }
    template<class... A> decltype(auto) emplace_back(A&&... a) { return Get().emplace_back(std::forward<A>(a)...); }
    template<class... A> decltype(auto) push_back(A&&... a) { return Get().push_back(std::forward<A>(a)...); }
    template<class... A> decltype(auto) emplace(A&&... a) { return Get().emplace(std::forward<A>(a)...); }
    template<class... A> decltype(auto) insert(A&&... a) { return Get().insert(std::forward<A>(a)...); }
    template<class K> auto find(const K& k)
    {
        if constexpr (requires { typename T::NullSafeEndTag; }) {
            return ptr ? ptr->find(k) : T::NullEnd();
        } else {
            return Get().find(k);
        }
    }
    auto begin() { return Get().begin(); }
    auto end()
    {
        if constexpr (requires { typename T::NullSafeEndTag; }) {
            return ptr ? ptr->end() : T::NullEnd();
        } else {
            return Get().end();
        }
    }
    template<class K> size_t count(const K& k) const { return ptr ? ptr->count(k) : 0u; }
    template<class K> bool contains(const K& k) const { return ptr ? ptr->contains(k) : false; }
    template<class K> decltype(auto) operator[](K&& k) { return Get()[std::forward<K>(k)]; }
    decltype(auto) back() { return Get().back(); }
    void reserve(size_t n) { Get().reserve(n); }
    template<class K> decltype(auto) erase(K&& k) { return Get().erase(std::forward<K>(k)); }
};

inline void TraceUnimplementedVtableSlot(const char* objectKind, UINT slot, void* self, void* caller,
                                         UINT_PTR arg1, UINT_PTR arg2, UINT_PTR arg3, UINT_PTR arg4) noexcept
{
    const UINT_PTR rva = ResolveCallerRva(caller);
    pc_compat::Trace("[pc_compat] Scarlett unimplemented vtable slot object=%s slot=0x%X self=%p "
                     "caller=%p rva=0x%llX args=0x%llX,0x%llX,0x%llX,0x%llX -> 0x80004001",
                     objectKind, slot, self, caller, static_cast<unsigned long long>(rva),
                     static_cast<unsigned long long>(arg1), static_cast<unsigned long long>(arg2),
                     static_cast<unsigned long long>(arg3), static_cast<unsigned long long>(arg4));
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
    // Hot multi-threaded recording/descriptor/material counters (striped per cache line).
    StripedAtomicU64<16u> closeCount{};
    StripedAtomicU64<16u> closeFlushTicks{};
    StripedAtomicU64<16u> closeRefreshTicks{};
    StripedAtomicU64<16u> closeNativeTicks{};
    StripedAtomicU64<16u> computeDispatchCount{};
    StripedAtomicU64<16u> computeDispatchTicks{};
    StripedAtomicU64<16u> materialExtractCount{};
    StripedAtomicU64<16u> materialExtractTicks{};
    StripedAtomicU64<16u> deferredFlushCount{};
    StripedAtomicU64<16u> deferredFlushTicks{};
    StripedAtomicU64<16u> sweepCount{};
    StripedAtomicU64<16u> sweepTicks{};
    StripedAtomicU64<16u> batchFlushCount{};
    StripedAtomicU64<16u> batchFlushTicks{};
    StripedAtomicU64<16u> tryDispatchCount{};
    StripedAtomicU64<16u> tryDispatchTicks{};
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
    CacheLineAtomicU64 execPrepTicks{};
    CacheLineAtomicU64 execLockWaitTicks{};
    CacheLineAtomicU64 execActiveStatusTicks{};
    CacheLineAtomicU64 execCollectTicks{};
    CacheLineAtomicU64 execNativeDriverTicks{};
    CacheLineAtomicU64 execRetireDestroyTicks{};
    CacheLineAtomicU64 execSignalTicks{};
    CacheLineAtomicU64 execTimestampPublishTicks{};
    CacheLineAtomicU64 execDeferredCompletionTicks{};
    CacheLineAtomicU64 execKeepAliveObjectsTotal{};
    CacheLineAtomicU64 csmPassCount{};
    CacheLineAtomicU64 csmPassTicks{};
    CacheLineAtomicU64 deferredPassCount{};
    CacheLineAtomicU64 deferredPassTicks{};
    CacheLineAtomicU64 unmatchedPathA_noFbOff{};
    CacheLineAtomicU64 unmatchedPathA_noChunk{};
    CacheLineAtomicU64 unmatchedPathA_tagMiss{};
    CacheLineAtomicU64 unmatchedPathBCD_noInst{};
    CacheLineAtomicU64 unmatchedPathBCD_noRawWorld{};
};

inline PhaseProfileCounters& GetPhaseProfileCounters() noexcept
{
    static alignas(64) PhaseProfileCounters counters{};
    return counters;
}

void RecordPresentTelemetry(UINT64 gbDraws, bool isScene3dActive,
                            double presMs = 0.0, double reclaimMs = 0.0) noexcept;
void FlushInProcessTelemetryNow(bool isExit = false) noexcept;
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

    ~ScopedPhaseTimer() noexcept
    {
        if (enabled_) {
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

template<typename Owner, std::size_t... Indices>
void FillNullVtableSlotsImpl(std::array<FARPROC, sizeof...(Indices)>& table,
                             std::index_sequence<Indices...>) noexcept
{
    ((table[Indices] ? void()
                     : void(table[Indices] = std::bit_cast<FARPROC>(
                           &Owner::template UnimplementedSlot<static_cast<UINT>(Indices * sizeof(FARPROC))>))),
     ...);
}

template<typename Owner, std::size_t Count>
void FillNullVtableSlots(std::array<FARPROC, Count>& table) noexcept
{
    FillNullVtableSlotsImpl<Owner>(table, std::make_index_sequence<Count>{});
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

DXGI_FORMAT ResolveMockQueryFormat(DXGI_FORMAT format, bool forDepthStencil, bool forUav) noexcept;
DXGI_FORMAT TranslateScarlettFormatToDesktop(DXGI_FORMAT format, ScarlettFormatUse use) noexcept;
D3D12_RESOURCE_DESC SanitizeMockResourceDesc(ID3D12Device& device, const D3D12_RESOURCE_DESC& desc) noexcept;
void MarkScarlettClearResource(IUnknown* object);
bool ComputeFastUmaHash64(const void* src, SIZE_T bytes, UINT64& outHash, bool& outHasNonZero) noexcept;
bool IsWritableCompletionQword(UINT64 resolvedAddress) noexcept;

struct WritableCompletionRegionCacheEntry {
    UINT64 regionBase = 0ull;
    UINT64 regionEnd = 0ull;
    SIZE_T regionSize = 0u;
    uint32_t hitsRemaining = 0u;
};

inline constexpr size_t kWritableCompletionCacheSize = 256u;
inline constexpr uint32_t kWritableCompletionCacheMaxHits = 4096u;

inline WritableCompletionRegionCacheEntry* ThreadWritableCompletionCache() noexcept
{
    thread_local WritableCompletionRegionCacheEntry s_cache[kWritableCompletionCacheSize]{};
    return s_cache;
}

inline size_t WritableCompletionCacheIndex(UINT64 addr) noexcept
{
    return static_cast<size_t>((addr >> 16u) & (kWritableCompletionCacheSize - 1u));
}

inline void InvalidateWritableCompletionCache(UINT64 resolvedAddress) noexcept
{
    auto* cache = ThreadWritableCompletionCache();
    WritableCompletionRegionCacheEntry& entry = cache[WritableCompletionCacheIndex(resolvedAddress)];
    entry.regionBase = 0ull;
    entry.regionEnd = 0ull;
    entry.regionSize = 0u;
    entry.hitsRemaining = 0u;
}

// Lock-free fast-path validator for completion QWORD writes:
//   Tier 1: xmem.dll O(1) placeholder pool bitmap via XMemCompatQueryUmaRange (zero VirtualQuery).
//   Tier 2: Thread-local 256-slot direct-mapped writable-region cache for non-placeholder pages.
//   Tier 3: VirtualQuery slow-path only on first-seen/evicted non-placeholder pages.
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

    auto* cache = ThreadWritableCompletionCache();
    WritableCompletionRegionCacheEntry& entry = cache[WritableCompletionCacheIndex(resolvedAddress)];
    if (entry.hitsRemaining > 0u &&
        resolvedAddress >= entry.regionBase &&
        entry.regionEnd >= entry.regionBase &&
        (entry.regionEnd - resolvedAddress) >= sizeof(UINT64)) {
        --entry.hitsRemaining;
        if (outRegionSize) {
            *outRegionSize = entry.regionSize;
        }
        return true;
    }

    MEMORY_BASIC_INFORMATION region{};
    if (!VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(resolvedAddress)),
                      &region, sizeof(region))) {
        if (resolvedAddress >= entry.regionBase && resolvedAddress < entry.regionEnd) {
            InvalidateWritableCompletionCache(resolvedAddress);
        }
        return false;
    }
    if (region.State != MEM_COMMIT || (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
        if (resolvedAddress >= entry.regionBase && resolvedAddress < entry.regionEnd) {
            InvalidateWritableCompletionCache(resolvedAddress);
        }
        return false;
    }
    const DWORD baseProtect = region.Protect & 0xFFu;
    if (baseProtect != PAGE_READWRITE && baseProtect != PAGE_EXECUTE_READWRITE) {
        if (resolvedAddress >= entry.regionBase && resolvedAddress < entry.regionEnd) {
            InvalidateWritableCompletionCache(resolvedAddress);
        }
        return false;
    }
    const UINT64 segBase = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(region.BaseAddress));
    const UINT64 segEnd = segBase + region.RegionSize;
    const bool ok =
        segEnd >= segBase && resolvedAddress >= segBase && (segEnd - resolvedAddress) >= sizeof(UINT64);
    if (!ok) {
        return false;
    }
    entry.regionBase = segBase;
    entry.regionEnd = segEnd;
    entry.regionSize = region.RegionSize;
    entry.hitsRemaining = kWritableCompletionCacheMaxHits;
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

namespace cmdlist3d {
void AppendUmaMaterialTelemetryFields(std::string& out) noexcept;
} // namespace cmdlist3d

struct CommandSignatureMeta {
    UINT primaryArgumentType = UINT_MAX;
    UINT primaryArgumentByteOffset = 0u;
    UINT byteStride = 0u;
    UINT numArguments = 0u;
    bool hasDrawIndexed = false;
    UINT drawIndexedByteOffset = 0u;
    bool isDrawInstanced = false;
    bool isDispatch = false;
    bool isDispatchMesh = false;
    bool isXboxExtendedDispatch = false;
    bool hasRootArgs = false;
};
void RegisterCommandSignatureMeta(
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
    pc_compat::ScarlettPresenter presenter{};
    pc_compat::ScarlettCommandSubmission submission{
        desktop.Get(), TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled()};
    ComPtr<IDXGIFactory2> cachedDxgiFactory{};
    std::weak_ptr<pc_compat::ScarlettVramBudget> vramBudget{};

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
    static void MaybeRunScene3DGpuProbe(ScarlettCommandQueue* self, ID3D12Resource* presentSrc) noexcept;
    static HRESULT STDMETHODCALLTYPE SuspendX(ScarlettCommandQueue* self, UINT flags);
    static HRESULT STDMETHODCALLTYPE ResumeX(ScarlettCommandQueue* self);
    static void STDMETHODCALLTYPE ExecuteCommandListsX(ScarlettCommandQueue* self, UINT count,
                                                        void* const* lists, UINT64 frameToken, UINT flags);
    static HRESULT STDMETHODCALLTYPE FlushGpuPageTableX(
        ScarlettCommandQueue* self, UINT count, const void* ranges, UINT64 gpuBase, UINT pageCount, UINT flags);

    template<UINT Slot>
    static HRESULT STDMETHODCALLTYPE UnimplementedSlot(
        void* self, UINT_PTR arg1, UINT_PTR arg2, UINT_PTR arg3, UINT_PTR arg4)
    {
        TraceUnimplementedVtableSlot("CommandQueue", Slot, self, _ReturnAddress(), arg1, arg2, arg3, arg4);
        return E_NOTIMPL;
    }
};

static_assert(std::is_standard_layout_v<ScarlettCommandQueue>);
const FARPROC* GetScarlettCommandQueueVTable() noexcept;

// ---------------------------------------------------------------------------
// 2. ActivePassForensicsStore
// ---------------------------------------------------------------------------

struct ActivePassForensicsStore {
    struct StreamSigKey {
        const void* root = nullptr;
        const void* vsPtr = nullptr;
        SIZE_T vsLen = 0;
        const void* psPtr = nullptr;
        SIZE_T psLen = 0;
        UINT numRtv = 0;
        UINT rtv0 = 0;
        UINT dsv = 0;
        UINT iaCount = 0;
        bool operator==(const StreamSigKey&) const noexcept = default;
    };
    struct StreamSigHash {
        size_t operator()(const StreamSigKey& k) const noexcept
        {
            size_t h = std::hash<const void*>{}(k.root);
            auto mix = [&](size_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); };
            mix(std::hash<const void*>{}(k.vsPtr));
            mix(k.vsLen);
            mix(std::hash<const void*>{}(k.psPtr));
            mix(k.psLen);
            mix((static_cast<size_t>(k.numRtv) << 24) ^ (static_cast<size_t>(k.rtv0) << 12) ^ k.dsv ^ (k.iaCount << 4));
            return h;
        }
    };

    std::mutex mutex;
    std::unordered_map<StreamSigKey, std::shared_ptr<std::vector<std::string>>, StreamSigHash> bySig;
    std::unordered_map<const void*, std::shared_ptr<std::vector<std::string>>> byPso;
    std::unordered_set<const void*> loggedPsos;
    std::atomic<UINT64> seq{0};

    static ActivePassForensicsStore& Instance() noexcept;

    void RecordStream(const void* titlePso, const D3D12_PIPELINE_STATE_STREAM_DESC& stream,
                      const void* unusedForensics = nullptr) noexcept;

    void TraceOnBind(const void* titlePso) noexcept;
};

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
    static bool LastQueriedGpuUploadHeapSupported() noexcept;
};

// ---------------------------------------------------------------------------
// 4. ActivePassSharedState
// ---------------------------------------------------------------------------

struct ActivePassSharedState {
    struct SyncedUmaTexture {
        UINT64 titleAddress = 0;
        UINT64 backingBytes = 0;
        UINT64 contentHash = 0;
    };

    static constexpr size_t kMaxScaleformWorldRtts = 256u;

    mutable std::mutex mutex;
    ComPtr<ID3D12Resource> lastOffscreenRt;
    DXGI_FORMAT lastOffscreenFormat = DXGI_FORMAT_UNKNOWN;
    bool hasFullResOffscreenRt_ = false;
    bool has4kOffscreenRt_ = false;
    std::unordered_set<const ID3D12Resource*> scaleformWorldRtts_;
    std::deque<const ID3D12Resource*> scaleformWorldRttOrder_;
    ComPtr<ID3D12Resource> lastHdrSceneRt;
    DXGI_FORMAT lastHdrSceneFormat = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource> lastLdrTonemapRt;
    DXGI_FORMAT lastLdrTonemapFormat = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource> probeUpscaleInput;
    ComPtr<ID3D12Resource> probeUpscaleOutput;
    ComPtr<ID3D12Resource> lastGBufferRt0;
    DXGI_FORMAT lastGBufferFmt0 = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource> lastGBufferRt1;
    DXGI_FORMAT lastGBufferFmt1 = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource> lastGBufferRt2;
    DXGI_FORMAT lastGBufferFmt2 = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource> lastGBufferDsv;
    DXGI_FORMAT lastGBufferDsvFmt = DXGI_FORMAT_UNKNOWN;
    UINT lastGBufferNumRts = 0;
    std::atomic<uint64_t> gbufferGeometryDrawsThisFrame{0};
    std::atomic<uint64_t> uiDrawsThisFrame{0};
    std::atomic<uint32_t> scene3dFramesPresented{0};
    std::atomic<bool> scene3dProbeDone{false};
    std::atomic<bool> scene3dExecTraceActive{false};
    std::atomic<bool> deferredPassThisFrame{false};
    std::atomic<bool> externalUpscaleActiveThisFrame{false};
    UINT64 globalFrameBufRes = 0;
    UINT64 globalFrameBufCpu = 0;
    UINT64 globalFrameBufBytes = 0;
    std::atomic<UINT64> globalFrameBufResAtomic{0u};
    std::atomic<UINT64> globalFrameBufCpuAtomic{0u};
    std::atomic<UINT64> globalFrameBufBytesAtomic{0u};
    UINT64 bindlessHeapBase = 0;
    UINT bindlessHeapCount = 0;
    std::atomic<UINT64> umaStreamingEpoch{1u};
    std::atomic<UINT64> umaMappingEpoch{1u};
    std::atomic<UINT64> umaUnmapEpoch{1u};
    std::atomic<UINT64> umaEvictionEpoch{1u};
    std::atomic<UINT64> frameCounter{0u};
    std::atomic<uint64_t> frameIndex{0u};
    std::atomic<uint32_t> frameUmaTexMaterializations{0u};
    std::atomic<uint64_t> translatedDrawsThisFrame{0u};
    std::atomic<uint64_t> translatedMeshDrawsThisFrame{0u};
    std::atomic<uint64_t> translated3dDrawsThisFrame{0u};
    std::unordered_map<ID3D12Resource*, SyncedUmaTexture> syncedUmaTextures;
    std::unordered_map<ID3D12Resource*, float> dsvLastClearDepth;
    std::unordered_map<ID3D12Resource*, UINT> gbufferUmaUploadedMip;
    std::unordered_map<ID3D12Resource*, UINT> gbufferUmaUploadedCount;
    std::unordered_map<ID3D12Resource*, UINT64> gbufferUmaUploadedEpoch;
    std::unordered_map<ID3D12Resource*, std::pair<UINT64, UINT64>> gbufferUmaVaRanges;
    std::unordered_map<ID3D12Resource*, UINT64> gbufferUmaZeroRetryFrame;

    ~ActivePassSharedState() noexcept;
    void InvalidateUmaTextureRange(UINT64 startVa, UINT64 endVa) noexcept;
    void RecordDsvClearDepth(ID3D12Resource* dsv, float depth) noexcept;
    float GetDsvClearDepth(ID3D12Resource* dsv, float fallback = 1.0f) noexcept;
    void NoteGBufferGeometryDraw() noexcept;
    bool HasGBufferGeometryThisFrame() const noexcept;
    void MarkDeferredPassThisFrame() noexcept;
    void ResetFrameCounters() noexcept;
    void RegisterGlobalFrameBuffer(const void* scarlettRes, UINT64 titleAddr, UINT64 widthBytes) noexcept;
    void RegisterBindlessHeap(UINT64 cpuStart, UINT numDescriptors) noexcept;
    void RecordOffscreenTarget(ID3D12Resource* resource, DXGI_FORMAT format, bool hasDepth = true) noexcept;
    void RecordScaleformWorldRtt(const ID3D12Resource* resource) noexcept;
    bool IsScaleformWorldRtt(const ID3D12Resource* resource) const noexcept;
    bool IsScene3DActive() const noexcept;
    bool IsScene3DActiveLocked() const noexcept;
    void RecordScaleformWorldRttLocked(const ID3D12Resource* resource) noexcept;
    ComPtr<ID3D12Resource> SnapshotOffscreenTarget(DXGI_FORMAT* outFormat = nullptr) noexcept;
    void RecordHdrSceneTarget(ID3D12Resource* resource, DXGI_FORMAT format) noexcept;
    ComPtr<ID3D12Resource> SnapshotHdrSceneTarget(DXGI_FORMAT* outFormat = nullptr) noexcept;
    void RecordLdrTonemapTarget(ID3D12Resource* resource, DXGI_FORMAT format) noexcept;
    ComPtr<ID3D12Resource> SnapshotLdrTonemapTarget(DXGI_FORMAT* outFormat = nullptr) noexcept;
    void RecordExternalUpscaleOutput(
        ID3D12Resource* colorIn,
        ID3D12Resource* outputOut,
        DXGI_FORMAT outputFmt,
        UINT outW,
        UINT outH) noexcept;
    void SnapshotUpscaleProbeTargets(ComPtr<ID3D12Resource>& input,
                                     ComPtr<ID3D12Resource>& output) noexcept;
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
        ID3D12Resource* const mutableRes = const_cast<ID3D12Resource*>(res);
        const D3D12_RESOURCE_DESC purgedDesc = mutableRes->GetDesc();
        const bool isBuffer = (purgedDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
        std::array<ComPtr<ID3D12Resource>, 9> toRelease;
        size_t releaseCount = 0u;
        {
            std::lock_guard<std::mutex> lock(mutex);
            const size_t erasedUma =
                gbufferUmaUploadedMip.erase(mutableRes) +
                gbufferUmaUploadedCount.erase(mutableRes) +
                gbufferUmaUploadedEpoch.erase(mutableRes) +
                gbufferUmaVaRanges.erase(mutableRes) +
                gbufferUmaZeroRetryFrame.erase(mutableRes) +
                syncedUmaTextures.erase(mutableRes);
            const size_t erasedDsv = dsvLastClearDepth.erase(mutableRes);
            const size_t erasedRtt = scaleformWorldRtts_.erase(res);
            if (erasedRtt > 0u) {
                std::erase(scaleformWorldRttOrder_, res);
            }
            if (lastOffscreenRt.Get() == res) {
                hasFullResOffscreenRt_ = false;
                has4kOffscreenRt_ = false;
            }
            auto clearIfMatch = [&](ComPtr<ID3D12Resource>& slot, DXGI_FORMAT& fmt) noexcept {
                if (slot.Get() == res) {
                    toRelease[releaseCount++] = std::move(slot);
                    fmt = DXGI_FORMAT_UNKNOWN;
                }
            };
            clearIfMatch(lastOffscreenRt, lastOffscreenFormat);
            clearIfMatch(lastHdrSceneRt, lastHdrSceneFormat);
            clearIfMatch(lastLdrTonemapRt, lastLdrTonemapFormat);
            clearIfMatch(lastGBufferRt0, lastGBufferFmt0);
            clearIfMatch(lastGBufferRt1, lastGBufferFmt1);
            clearIfMatch(lastGBufferRt2, lastGBufferFmt2);
            clearIfMatch(lastGBufferDsv, lastGBufferDsvFmt);
            if (probeUpscaleInput.Get() == res) {
                toRelease[releaseCount++] = std::move(probeUpscaleInput);
            }
            if (probeUpscaleOutput.Get() == res) {
                toRelease[releaseCount++] = std::move(probeUpscaleOutput);
            }
            // Keep global umaEvictionEpoch bump whenever any texture or tracked UMA/RT/DS
            // resource is purged so raw ID3D12Resource* texture caches (MatCacheEntry,
            // UmaTlsUploadedCacheState, CutoutAlpha) never see dangling pointers or ABA reuse.
            // Pure transient buffers absent from all texture/RT maps skip this bump because
            // buffer caches invalidate via g_srvWriteBufInvalidateEpoch instead.
            if (!isBuffer || erasedUma > 0u || erasedDsv > 0u || erasedRtt > 0u || releaseCount > 0u) {
                umaEvictionEpoch.fetch_add(1u, std::memory_order_release);
            }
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
};

struct TranslatedGraphicsReadyState {
    pc_compat::translated_gfx::TranslatedPassInfo pass{};
    UINT rawViewsBase = 0;
    D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    UINT firstVertexBufferSlot = 0;
    std::span<const D3D12_VERTEX_BUFFER_VIEW> vertexBuffers;
    D3D12_INDEX_BUFFER_VIEW indexBuffer{};
    ID3D12Resource* strideBuffer = nullptr;
    pc_compat::translated_gfx::ResolveGraphicsRootVaFn resolveRootVa = nullptr;
    void* rootVaContext = nullptr;
    std::span<ID3D12Resource* const> resources;
};

// A successful provider certifies the exact bound raster state, current PSO,
// all shader-accessible heap slots (including dynamic indices and raw aliases),
// and ready resource states for this command. Supply exact IA views as needed,
// a complete published stride buffer when required, and all referenced resources
// that need fence retention. Root VA resolution must certify the buffer state
// and bounds required by the plan. The provider must not record commands.
// Returned spans and descriptor contents must remain valid for recording, and
// the published descriptor contents must be protected through fence completion.
using TranslatedGraphicsStateProvider = bool (*)(
    const ScarlettCommandList&, const TranslatedGraphicsCommand&,
    TranslatedGraphicsReadyState&, const char** reason) noexcept;

struct ScarlettCommandList {
    struct StagedIndexSlice {
        UINT64 titleAddress = 0;
        UINT sizeInBytes = 0;
        UINT64 offset = 0;
        UINT64 edgeHash = 0;
        ComPtr<ID3D12Resource> resource;
    };

    pc_compat::ScarlettCommandStream stream;
    ComPtr<ID3D12GraphicsCommandList> desktop;
    // Keep the last native queue's completion marker across ResetX and queue changes.
    std::mutex translatedSubmitMutex;
    ComPtr<ID3D12Fence> translatedSubmitFence;
    UINT64 translatedSubmitValue = 0;
    ComPtr<ID3D12CommandAllocator> allocator;
    pc_compat::ScarlettGpuSharedMemory frameWrites;
    std::vector<ComPtr<ID3D12Resource>> frameMarkerUploads;
    std::vector<std::pair<UINT64, UINT64>> deferredCompletionWrites;
    struct ScratchArenaBlock {
        void* base = nullptr;
        SIZE_T capacity = 0;
        SIZE_T cursor = 0;
    };
    std::vector<ScratchArenaBlock> scratchArenaBlocks;
    std::vector<ComPtr<ID3D12Resource>> indexBufferUploads;
    std::vector<ComPtr<ID3D12Resource>> transferResources;
    std::vector<std::pair<ID3D12Resource*, UINT64>> checkedUmaTexturesThisList;
    std::shared_ptr<pc_compat::ScarlettUmaUploader> umaUploader;
    std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry> resourceRegistry;
    std::shared_ptr<pc_compat::ScarlettSrvBackingResolver> srvBacking;
    std::vector<StagedIndexSlice> stagedIndexSlices;
    UINT64 indexUploadCursor = 0;
    UINT64 indexUploadCapacity = 0;
    pipeline_binding::VertexBufferStagingPool vertexBufferStaging;
    pc_compat::ScarlettTimestampReadback timestamps;
    std::shared_ptr<pc_compat::ScarlettDescriptorBridge> descriptors;
    std::shared_ptr<pc_compat::ScarlettDescriptorReverseMap> descriptorReverseMap;
    std::shared_ptr<ActivePassSharedState> activePassShared;
    pc_compat::ScarlettClearResources clearResources;
    std::vector<ComPtr<ID3D12DescriptorHeap>> boundDescriptorHeaps;
    std::shared_ptr<pipeline_binding::GraphicsPipelineRegistry> pipelineRegistry;
    pipeline_binding::GraphicsPipelineRecording graphicsRecording;
    std::shared_ptr<pc_compat::scarlett_compute::ComputePipelineRegistry> computeRegistry;
    std::shared_ptr<pc_compat::scarlett_compute::RootSignatureCatalog> rootSignatureCatalog;
    pc_compat::scarlett_compute::ComputeCommandRecording computeRecording;
    pc_compat::scarlett_compute::StagedRootConstants stagedGraphicsRootConstants;
    static constexpr UINT kTranslatedGraphicsRootSlots =
        pc_compat::scarlett_compute::StagedRootConstants::kMaxParams;
    TranslatedGraphicsStateProvider translatedGraphicsStateProvider = nullptr;
    std::array<pc_compat::translated_gfx::StagedGraphicsTable, kTranslatedGraphicsRootSlots>
        translatedGraphicsTables{};
    std::array<pc_compat::translated_gfx::StagedGraphicsRootDescriptor, kTranslatedGraphicsRootSlots>
        translatedGraphicsRootDescriptors{};
    std::array<UINT64, kTranslatedGraphicsRootSlots> translatedGraphicsConstantWrites{};
    std::vector<ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease>> dynamicTableLeases;
    UINT64 dynamicTableLeasesGeneration = 0ull;
    UINT64 cpuCopyMutationEpoch = 0ull;

    void ResetTranslatedGraphicsArguments() noexcept
    {
        translatedGraphicsTables = {};
        translatedGraphicsRootDescriptors = {};
        translatedGraphicsConstantWrites = {};
        if (dynamicTableLeasesGeneration != recordingGeneration && !dynamicTableLeases.empty()) {
            dynamicTableLeases.clear();
        }
    }

    void InvalidateTranslatedGraphicsArgument(UINT slot) noexcept
    {
        if (slot < kTranslatedGraphicsRootSlots) {
            translatedGraphicsTables[slot] = {};
            translatedGraphicsRootDescriptors[slot] = {};
            translatedGraphicsConstantWrites[slot] = 0;
        }
    }

    [[nodiscard]] bool TryRecordTranslatedGraphics(const TranslatedGraphicsCommand& command) noexcept;
    [[nodiscard]] bool TryRecordTranslatedExecuteIndirect(
        void* cmdSig, UINT maxCount, void* argBuffer, UINT64 argOffset,
        void* countBuffer, UINT64 countOffset) noexcept;
    [[nodiscard]] bool TryRecordTranslatedIndirectCompute(
        ID3D12CommandSignature* cmdSig, UINT maxCount, ID3D12Resource* clampedArgs,
        UINT64 clampedArgOffset, ID3D12Resource* countBuf, UINT64 countOffset) noexcept;
    void FinalizeTranslatedIndirectScratch() noexcept;
    // Call after any existing custom handler has declined a verified direct dispatch.
    [[nodiscard]] static bool TryDispatchTranslatedMesh(
        ScarlettCommandList* self, UINT groupsX, UINT groupsY, UINT groupsZ) noexcept;
    std::shared_ptr<pc_compat::ScarlettIndirectClampPass> indirectClampPass;
    std::unique_ptr<pc_compat::ScarlettIndirectClampPass::ListScratch> indirectClampScratch;
    const void* graphicsPipelineIdentity = nullptr;
    const void* lastBoundTitleRoot = nullptr;
    ID3D12RootSignature* activeDesktopGraphicsRoot = nullptr;
    bool desktopGraphicsRootClobbered = false;
    std::array<ID3D12DescriptorHeap*, 2> activeDesktopDescriptorHeaps{};
    UINT activeDesktopDescriptorHeapCount = 0;
    pc_compat::ScarlettBoundAttachments clearAttachments{};
    pc_compat::ScarlettAttachmentScratch attachmentScratch{};
    UINT64 recordingGeneration = 1;
    UINT recordedClearDraws = 0;
    UINT recordedActiveUiDraws = 0;
    UINT recordedActiveBlitDraws = 0;
    UINT recordedGBufferDraws = 0;
    UINT execProbeFlags = 0; // bit0=clrRtv bit1=clrDsv bit2=gb bit3=def bit4=sky bit5=tm bit6=up bit7=p5 bit8=ui bit9=clrDraw
    float execProbeDsvClear = -1.0f;
    ID3D12Resource* execProbeClearRtvRes = nullptr;
    ID3D12Resource* execProbeClearDsvRes = nullptr;
    UINT64 lastRootSrv160Va = 0;
    std::array<UINT64, 8> lastRootSrv160VaByParam{};
    UINT8 lastRootSrv160Mask = 0u;
    UINT8 lastRootSrv160LastParam = 0u;
    UINT32 lastRootC32Dw0 = 0;
    UINT32 lastRootC32Dw1 = 0;
    bool hasLastRootC32 = false;
    UINT64 activeListR15Off = 0;
    std::vector<UINT64> candidateListR15Offsets;
    uint64_t lastExecuteIndirectCmdSig = 0;
    UINT lastExecuteIndirectMaxCount = 0;
    UINT64 lastExecuteIndirectCountBuf = 0;
    UINT64 lastExecuteIndirectCountOff = 0;
    bool lastPipelineWasCompute = false;
    const void* computeFastRejectPso = nullptr;
    const void* computeFastRejectRoot = nullptr;
    const void* computeFastRejectCaller = nullptr;
    UINT8 computeFastRejectDimClass = 0u;
    bool isKnownNoOpMockPso = false;
    std::vector<uint64_t> recordedComputeCullOffsets;
    UINT64 recordedComputeCullGeneration = 0;
    std::vector<uint8_t> recordedComputeCullIngested;
    StdLayoutBox<std::unordered_set<UINT64>> checkedUmaTexturesSet;
    UINT64 lastStagedVbVa = 0;
    UINT lastStagedVbBytes = 0;
    UINT lastStagedVbStride = 0;
    D3D12_VERTEX_BUFFER_VIEW lastNativeVbView{};
    static constexpr size_t kMaxTrackedClassicVbSlots = 16u;
    std::array<D3D12_VERTEX_BUFFER_VIEW, kMaxTrackedClassicVbSlots> lastStagedVbViews{};
    UINT64 lastStagedIbVa = 0;
    UINT lastStagedIbBytes = 0;
    D3D12_INDEX_BUFFER_VIEW lastNativeIbView{};
    std::array<UINT64, 4> lastRootTableArg{};
    D3D12_VIEWPORT lastViewport{};
    bool hasLastViewport = false;
    std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> lastViewports{};
    UINT lastViewportCount = 0u;
    D3D12_RECT lastScissor{};
    bool hasLastScissor = false;
    std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> lastScissors{};
    UINT lastScissorCount = 0u;
    bool hasLastDepthBounds = false;
    FLOAT lastDepthBoundsMin = 0.0f;
    FLOAT lastDepthBoundsMax = 1.0f;
    UINT lastStencilRef = 0u;
    bool hasLastBlendFactor = false;
    std::array<FLOAT, 4> lastBlendFactor{1.0f, 1.0f, 1.0f, 1.0f};
    CachedDeviceFeatures cachedFeatures{};
    D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    using ExternalPassNotifierDeleter = void (*)(pc_compat::IScarlettExternalPassNotifier*) noexcept;
    std::unique_ptr<pc_compat::IScarlettExternalPassNotifier, ExternalPassNotifierDeleter> externalPassNotifier{nullptr, nullptr};
    bool hasFrameWrites = false;
    std::atomic<ULONG> refs{1};
    HRESULT recordingStatus = S_OK;
    bool poolView = false;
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
                           UINT64 detail = 0ull, UINT8 flags = 0u) noexcept
    {
        const UINT32 seq = recentOpTotal++;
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
    }

    ScarlettCommandList(ComPtr<ID3D12GraphicsCommandList>&& native, ID3D12CommandAllocator* initialAllocator,
                        bool inPool, const std::shared_ptr<pc_compat::ScarlettDescriptorBridge>& bridge)
        : desktop(std::move(native)), allocator(initialAllocator), descriptors(bridge), poolView(inPool)
    {
        if (desktop) {
            desktop->GetDevice(IID_PPV_ARGS(&cachedDesktopDevice));
        }
    }

    ~ScarlettCommandList()
    {
        for (auto& blk : scratchArenaBlocks) {
            if (blk.base) {
                VirtualFree(blk.base, 0, MEM_RELEASE);
                blk.base = nullptr;
            }
        }
        scratchArenaBlocks.clear();
    }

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
    static HRESULT STDMETHODCALLTYPE ResetX(ScarlettCommandList* self, ID3D12CommandAllocator* allocator,
                                             UINT flags, UINT options);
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

    // Defined out-of-line in cmdlist_binding.cpp alongside DispatchX / DispatchWithFlagsX.
    template<UINT Slot>
    static void DispatchCommon(
        ScarlettCommandList* self, const char* opName,
        UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags, void* caller);

    static void STDMETHODCALLTYPE DispatchX(
        ScarlettCommandList* self, UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ);
    static void STDMETHODCALLTYPE DispatchWithFlagsX(
        ScarlettCommandList* self, UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags);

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
    static UINT64 ComputeEdgeHash(const std::byte* head, size_t headBytes,
                                  const std::byte* tail, size_t tailBytes) noexcept;
    HRESULT StageIndexBufferUpload(const D3D12_INDEX_BUFFER_VIEW& view,
                                   pipeline_binding::ResolvedIndexBuffer& resolved);
    static void STDMETHODCALLTYPE SetIndexBufferX(ScarlettCommandList* self, const D3D12_INDEX_BUFFER_VIEW* titleView);
    static void STDMETHODCALLTYPE SetGraphicsState258X(ScarlettCommandList* self, UINT value);
    static void STDMETHODCALLTYPE SetSampleCoverageMaskX(ScarlettCommandList* self, UINT64 mask);
    static void STDMETHODCALLTYPE SetRenderTargetsX(ScarlettCommandList* self, UINT count,
        const D3D12_CPU_DESCRIPTOR_HANDLE* targets, BOOL contiguous, const D3D12_CPU_DESCRIPTOR_HANDLE* depth);

    template<UINT Slot, class... Args>
    static void STDMETHODCALLTYPE RejectUnresolvedRecordingX(ScarlettCommandList* self, Args... args)
    {
        pc_compat::RejectScarlettRecording<Slot>(self->recordingStatus, self, _ReturnAddress(), args...);
    }

    template<UINT Slot, class... Args>
    static void STDMETHODCALLTYPE MockOrRejectRecordingX(ScarlettCommandList* self, Args... args)
    {
        if (FAILED(self->recordingStatus)) {
            return;
        }
        if (self->closed) {
            self->RecordFailure("MockOrRejectRecordingX", Slot, _ReturnAddress(), DXGI_ERROR_INVALID_CALL);
            return;
        }
        if (ScarlettGraphicsMockEnabled()) {
            constexpr std::size_t kValueSlots = (sizeof...(Args) > 5) ? sizeof...(Args) : 5;
            std::array<UINT64, kValueSlots> values{};
            std::size_t index = 0;
            ((values[index++] = TraceArgValue(args)), ...);
            (void)index;
            if constexpr (Slot == 0x150) {
                pc_compat::Scarlett3DFrameCapture::Instance().OnRootVa(
                    self, "CBV150", self->graphicsPipelineIdentity,
                    static_cast<UINT>(values[0]), values[1]);
            } else if constexpr (Slot == 0x1E8) {
                pc_compat::Scarlett3DFrameCapture::Instance().OnIndirect1E8(
                    self, self->graphicsPipelineIdentity, self->clearAttachments,
                    values[0], values[1], values[2], values[3], values[4],
                    kValueSlots > 5 ? values[5] : 0ull);
                self->lastExecuteIndirectCmdSig = values[0];
                self->lastExecuteIndirectMaxCount = static_cast<UINT>(values[1]);
                self->lastExecuteIndirectCountBuf = values[4];
                self->lastExecuteIndirectCountOff = (kValueSlots > 5 ? values[5] : 0ull);
            } else if constexpr (Slot == 0x408) {
                pc_compat::Scarlett3DFrameCapture::Instance().OnDispatchMesh408(
                    self, self->graphicsPipelineIdentity, self->clearAttachments,
                    values[0], values[1], values[2], values[3]);
            }
            if (Enabled(L"PC_COMPAT_D3D12_TRACE_ACTIVE_PASSES")) {
                if constexpr (Slot == 0x120 || Slot == 0x140 || Slot == 0x68) {
                    static std::mutex activePeekMutex;
                    static std::array<std::pair<const void*, UINT64>, 16> peeked{};
                    static size_t peekCount = 0;
                    const std::pair<const void*, UINT64> pkey{self->graphicsPipelineIdentity, values[0]};
                    bool doPeek = false;
                    {
                        std::lock_guard<std::mutex> lock(activePeekMutex);
                        bool seen = false;
                        for (size_t i = 0; i < peekCount; ++i) {
                            if (peeked[i] == pkey) { seen = true; break; }
                        }
                        if (!seen && peekCount < peeked.size()) {
                            peeked[peekCount++] = pkey;
                            doPeek = true;
                        }
                    }
                    if (doPeek) {
                        if constexpr (Slot == 0x120) {
                            UINT32 w[16]{};
                            const bool ok = values[1] != 0 && FastSehCopyCurrentProcessMemory(
                                w, reinterpret_cast<const void*>(static_cast<UINT_PTR>(values[1])),
                                sizeof(w));
                            const SIZE_T got = ok ? sizeof(w) : 0u;
                            pc_compat::Trace("[pc_compat][active_pass] 0x120 pso=%p p=%llu arg=0x%llX read=%u(%zu) "
                                             "w=%08X %08X %08X %08X %08X %08X %08X %08X | %08X %08X %08X %08X %08X %08X %08X %08X",
                                             self->graphicsPipelineIdentity,
                                             static_cast<unsigned long long>(values[0]),
                                             static_cast<unsigned long long>(values[1]),
                                             ok ? 1u : 0u, got,
                                             w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7],
                                             w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15]);
                        } else if constexpr (Slot == 0x140) {
                            UINT32 c[8]{};
                            const size_t want = (std::min)(static_cast<size_t>(values[1]), size_t{8}) * sizeof(UINT32);
                            const bool ok = values[2] != 0 && want > 0 && FastSehCopyCurrentProcessMemory(
                                c, reinterpret_cast<const void*>(static_cast<UINT_PTR>(values[2])),
                                want);
                            const SIZE_T got = ok ? want : 0u;
                            pc_compat::Trace("[pc_compat][active_pass] 0x140 pso=%p p=%llu n=%llu off=%llu read=%u(%zu) "
                                             "c=%08X %08X %08X %08X %08X %08X %08X %08X",
                                             self->graphicsPipelineIdentity,
                                             static_cast<unsigned long long>(values[0]),
                                             static_cast<unsigned long long>(values[1]),
                                             static_cast<unsigned long long>(values[3]),
                                             ok ? 1u : 0u, got,
                                             c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7]);
                        } else if constexpr (Slot == 0x68) {
                            UINT32 vb[16]{};
                            UINT16 ib[12]{};
                            if (self->lastStagedVbVa) {
                                static_cast<void>(FastSehCopyCurrentProcessMemory(
                                    vb,
                                    reinterpret_cast<const void*>(static_cast<UINT_PTR>(self->lastStagedVbVa)),
                                    sizeof(vb)));
                            }
                            if (self->lastStagedIbVa) {
                                static_cast<void>(FastSehCopyCurrentProcessMemory(
                                    ib,
                                    reinterpret_cast<const void*>(static_cast<UINT_PTR>(self->lastStagedIbVa)),
                                    sizeof(ib)));
                            }
                            pc_compat::Trace("[pc_compat][active_pass] 0x68 pso=%p idx=%llu startI=%llu baseV=%lld "
                                             "vb=0x%llX(s=%u) vbW=%08X %08X %08X %08X | %08X %08X %08X %08X | "
                                             "ib=%u,%u,%u,%u,%u,%u",
                                             self->graphicsPipelineIdentity,
                                             static_cast<unsigned long long>(values[0]),
                                             static_cast<unsigned long long>(values[2]),
                                             static_cast<long long>(static_cast<INT32>(values[3])),
                                             static_cast<unsigned long long>(self->lastStagedVbVa),
                                             self->lastStagedVbStride,
                                             vb[0], vb[1], vb[2], vb[3], vb[4], vb[5], vb[6], vb[7],
                                             ib[0], ib[1], ib[2], ib[3], ib[4], ib[5]);
                        }
                    }
                }
            }
            static std::atomic<UINT64> mockCount{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(mockCount, sample)) {
                const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
                pc_compat::Trace("[pc_compat] Scarlett graphics mock slot=0x%X list=%p pso=%p rva=0x%llX "
                                 "argc=%zu args=%016llX,%016llX,%016llX,%016llX,%016llX -> 0x00000000 (sample=%llu)",
                                 Slot, self, self->graphicsPipelineIdentity, static_cast<unsigned long long>(rva),
                                 sizeof...(Args), values[0], values[1], values[2], values[3], values[4],
                                 static_cast<unsigned long long>(sample));
            }
            return;
        }
        if constexpr (sizeof...(Args) <= 5) {
            pc_compat::RejectScarlettRecording<Slot>(self->recordingStatus, self, _ReturnAddress(), args...);
        } else {
            std::array<UINT64, sizeof...(Args)> values{};
            std::size_t index = 0;
            ((values[index++] = TraceArgValue(args)), ...);
            (void)index;
            pc_compat::RejectScarlettRecording<Slot>(
                self->recordingStatus, self, _ReturnAddress(),
                values[0], values[1], values[2], values[3], values[4]);
        }
    }

    __declspec(noinline) static void STDMETHODCALLTYPE SetGraphicsRootSrvX(ScarlettCommandList* self,
                                                                            UINT parameter, UINT64 titleVA);
    static void STDMETHODCALLTYPE SetGraphicsRootDescriptorTableX(
        ScarlettCommandList* self, UINT rootParameterIndex, UINT64 baseDescriptor);
    static void STDMETHODCALLTYPE DrawIndexedInstancedX(
        ScarlettCommandList* self, UINT indexCount, UINT instanceCount,
        UINT startIndex, INT baseVertex, UINT startInstance);
    static void STDMETHODCALLTYPE DrawInstancedX(ScarlettCommandList* self, UINT vertexCount, UINT instanceCount,
                                                  UINT startVertex, UINT startInstance);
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

    template<UINT Slot>
    static HRESULT STDMETHODCALLTYPE UnsupportedRecording(void* list, UINT word1, UINT word2, UINT word3, UINT64 word4)
    {
        const auto self = static_cast<ScarlettCommandList*>(list);
        if (FAILED(self->recordingStatus)) {
            return self->recordingStatus;
        }
        if (ScarlettGraphicsMockEnabled()) {
            pc_compat::Trace("[pc_compat] Scarlett command list slot 0x%X mock success args=%08X %08X %08X %016llX",
                             Slot, word1, word2, word3, static_cast<unsigned long long>(word4));
            return S_OK;
        }
        self->RecordFailure("UnsupportedRecording", Slot, _ReturnAddress(), E_NOTIMPL, word1, word2, word3);
        pc_compat::Trace("[pc_compat] Scarlett command list slot 0x%X unsupported args=%08X %08X %08X %016llX",
                         Slot, word1, word2, word3, static_cast<unsigned long long>(word4));
        return E_NOTIMPL;
    }

    template<UINT Slot>
    static HRESULT STDMETHODCALLTYPE UnimplementedSlot(
        void* list, UINT_PTR arg1, UINT_PTR arg2, UINT_PTR arg3, UINT_PTR arg4)
    {
        const auto self = static_cast<ScarlettCommandList*>(list);
        if (self && SUCCEEDED(self->recordingStatus)) {
            self->recordingStatus = E_NOTIMPL;
        }
        TraceUnimplementedVtableSlot("CommandList", Slot, list, _ReturnAddress(), arg1, arg2, arg3, arg4);
        return E_NOTIMPL;
    }
};

static_assert(std::is_standard_layout_v<ScarlettCommandList>);
static_assert(offsetof(ScarlettCommandList, stream) == 0);
const FARPROC* GetScarlettCommandListVTable(bool graphicsBinding, bool computeBinding, bool nativeTransfers) noexcept;
bool IsScarlettCommandListVTable(const void* vtable) noexcept;
void NotifyTargetedUmaTexturesInvalidated(std::span<ID3D12Resource* const> textures) noexcept;
void EnsureNativeIaBuffersStaged(ScarlettCommandList* self) noexcept;

// ---------------------------------------------------------------------------
// 6. ScarlettDescriptorHeap
// ---------------------------------------------------------------------------

struct ScarlettDescriptorHeap {
    const FARPROC* vtable;
    ComPtr<ID3D12DescriptorHeap> desktop;
    SIZE_T mockCpuStart = 0;
    std::atomic<ULONG> refs{1};
    std::shared_ptr<pc_compat::ScarlettDescriptorBridge> bridge;
    std::unique_ptr<pc_compat::ScarlettDescriptorBridge::Heap> translated;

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
struct ResourceLifecycleState {
    ResourceLifecycleState() noexcept;
    ~ResourceLifecycleState() noexcept;
    ResourceLifecycleState(const ResourceLifecycleState&) = delete;
    ResourceLifecycleState& operator=(const ResourceLifecycleState&) = delete;

    std::weak_ptr<pc_compat::ScarlettVramBudget> vramBudget;
    std::weak_ptr<pc_compat::ScarlettDescriptorReverseMap> descriptorReverseMap;
    std::weak_ptr<pc_compat::ScarlettDescriptorBridge> descriptors;
    std::weak_ptr<ActivePassSharedState> activePassShared;
    std::weak_ptr<pc_compat::ScarlettSrvBackingResolver> srvBacking;
};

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
    pc_compat::ScarlettFrameTiming frameTiming{
        pc_compat::SelectScarlettFrameTimingMode(ScarlettGraphicsMockEnabled())};
    std::shared_ptr<pc_compat::ScarlettDescriptorBridge> descriptors;
    std::shared_ptr<pipeline_binding::GraphicsPipelineRegistry> pipelineRegistry;
    std::shared_ptr<pc_compat::scarlett_compute::ComputePipelineRegistry> computeRegistry;
    std::shared_ptr<pc_compat::scarlett_compute::RootSignatureCatalog> rootSignatureCatalog;
    std::shared_ptr<pc_compat::ScarlettDiagnosticPsoCache> diagnosticPsoCache;
    std::shared_ptr<pc_compat::ScarlettDiagnosticPsoTraceSummary> diagnosticPsoTrace;
    std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry> resourceRegistry;
    std::shared_ptr<pc_compat::ScarlettUmaUploader> umaUploader;
    std::shared_ptr<pc_compat::ScarlettAddressRangeTable> addressRanges;
    std::shared_ptr<pc_compat::ScarlettSrvBackingResolver> srvBacking;
    std::shared_ptr<pc_compat::ScarlettDescriptorReverseMap> descriptorReverseMap;
    std::shared_ptr<ActivePassSharedState> activePassShared;
    CachedDeviceFeatures cachedFeatures{};
    std::shared_ptr<pc_compat::ScarlettVramBudget> vramBudget;
    std::shared_ptr<ResourceLifecycleState> lifecycleState;
    std::shared_ptr<pc_compat::ScarlettIndirectClampPass> indirectClampPass;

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
        UINT count, const D3D12_RESOURCE_DESC* descs, D3D12_RESOURCE_ALLOCATION_INFO1* details);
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
    static void RegisterComputePipelineObject(
        ScarlettDevice* self,
        void* createdObj,
        ID3D12RootSignature* root,
        bool isMockFallback,
        bool hasSynthesizedRoot,
        const pc_compat::ComputeShaderInspection* inspection,
        UINT creationSlot,
        ID3D12RootSignature* translatedRoot = nullptr,
        std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedComputePlan> translatedPlan = {},
        ID3D12PipelineState* nativePipelineOverride = nullptr) noexcept;
    static ID3D12PipelineState* UnwrapComputePipelineProxy(ID3D12PipelineState* pipeline) noexcept;
    static ID3D12PipelineState* TryUnwrapComputePageable(ID3D12Pageable* object) noexcept;
    static HRESULT STDMETHODCALLTYPE CreateComputePipelineState(
        ScarlettDevice* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE CreateComputePipelineStateX(
        ScarlettDevice* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
        UINT64 option1, UINT64 option2, REFIID iid, void** out);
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
    static HRESULT STDMETHODCALLTYPE GetFrameEventsX(ScarlettDevice* self, UINT64 frameToken, UINT eventMask,
                                                     UINT* pInOutCount,
                                                     pc_compat::ScarlettFrameEventRecord* pOutEvents);
    static UINT64 ComputeMockBackingBytes(ID3D12Device& desktop, const D3D12_RESOURCE_DESC& requested,
                                          const D3D12_RESOURCE_DESC& native) noexcept;
    static void OnScarlettResourceDestroyed(void* ctx, ID3D12Resource* nativeRes,
                                            UINT64 accountedBytes, bool isL1) noexcept;
    static void OnScarlettLazyResourceDestroyed(void* ctx, pc_compat::ScarlettResource* self,
                                                UINT64 lazyDeferredBytes) noexcept;
    static HRESULT WrapScarlettResource(ScarlettDevice* self, ID3D12Resource* native, const void* titleAddress,
                                        UINT64 backingBytes, REFIID iid, void** out,
                                        const D3D12_RESOURCE_DESC* scarlettDesc = nullptr,
                                        bool isDefaultHeap = true,
                                        pc_compat::ScarlettResourceDestroyHook destroyHook = {},
                                        bool* outWrapped = nullptr) noexcept;
    static constexpr D3D12_HEAP_PROPERTIES MakeL0SystemHeapProperties() noexcept
    {
        return D3D12_HEAP_PROPERTIES{
            D3D12_HEAP_TYPE_CUSTOM,
            D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE,
            D3D12_MEMORY_POOL_L0,
            1u,
            1u};
    }
    static HRESULT CreateUmaResource(void* device, const void* titleAddress, const D3D12_RESOURCE_DESC* desc,
                                     REFIID iid, void** out, const char* sourceTag,
                                     const D3D12_HEAP_PROPERTIES* properties = nullptr,
                                     const D3D12_CLEAR_VALUE* clear = nullptr);
    static HRESULT STDMETHODCALLTYPE CreateResourceFromAddressX(
        void* device, const void* titleAddress, const D3D12_RESOURCE_DESC* desc, UINT, const void*, REFIID iid,
        void** out);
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
    static HRESULT STDMETHODCALLTYPE RegisterAddressRangeX(void* device, const void* address, UINT pages, UINT64* out);
    static HRESULT STDMETHODCALLTYPE CreateRootSignature(
        ScarlettDevice* self, UINT nodeMask, const void* blob, SIZE_T blobBytes, REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE CreateDerivedGraphicsPipelineX(
        ScarlettDevice* self, const void* base, UINT count, const void* overrides, REFIID iid, void** out);
    static HRESULT CreateNativeGraphicsStream(ScarlettDevice* self,
        const D3D12_PIPELINE_STATE_STREAM_DESC& stream, REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE CreateGraphicsStreamX(
        ScarlettDevice* self, const D3D12_PIPELINE_STATE_STREAM_DESC* stream, REFIID iid, void** out);
    static HRESULT STDMETHODCALLTYPE DeserializeGraphicsPipelineStateX(
        ScarlettDevice* self, const void* desc, REFIID iid, void** out);

    template<UINT Slot>
    static HRESULT STDMETHODCALLTYPE UnimplementedSlot(
        void* device, UINT_PTR arg1, UINT_PTR arg2, UINT_PTR arg3, UINT_PTR arg4)
    {
        TraceUnimplementedVtableSlot("Device", Slot, device, _ReturnAddress(), arg1, arg2, arg3, arg4);
        return E_NOTIMPL;
    }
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
            if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CreateRenderTargetView)> ||
                          std::is_same_v<decltype(Method), decltype(&ID3D12Device::CreateDepthStencilView)>) {
                const auto handleAttachment = [self](ID3D12Resource* resource, const auto* desc,
                                                     D3D12_CPU_DESCRIPTOR_HANDLE dest) {
                    using Desc = std::remove_cvref_t<decltype(*desc)>;
                    constexpr bool isRtv = std::is_same_v<Desc, D3D12_RENDER_TARGET_VIEW_DESC>;
                    constexpr const char* kind = isRtv ? "RTV" : "DSV";
                    Desc translated{};
                    const Desc* effectiveDesc = desc;
                    if (ScarlettGraphicsMockEnabled() && desc &&
                        FastSehCopyCurrentProcessMemory(&translated, desc, sizeof(translated))) {
                        const DXGI_FORMAT mapped = TranslateScarlettFormatToDesktop(
                            translated.Format,
                            isRtv ? ScarlettFormatUse::RenderTarget : ScarlettFormatUse::DepthStencil);
                        if (mapped != translated.Format) {
                            translated.Format = mapped;
                            effectiveDesc = &translated;
                        }
                    }
                    const HRESULT hr = ((*self->descriptors).*Translate)(resource, effectiveDesc, dest);
                    if (FAILED(hr) || Enabled(L"PC_COMPAT_D3D12_TRACE_ATTACHMENT_WRITES")) {
                        Desc snapshot{};
                        const bool readable = desc && FastSehCopyCurrentProcessMemory(
                                                          &snapshot, desc, sizeof(snapshot));
                        pc_compat::Trace("[pc_compat] Scarlett attachment write kind=%s title=0x%llX resource=%p "
                            "desc=%p descReadable=%u viewFormat=%u viewDimension=%u hr=0x%08lX",
                            kind, dest.ptr, resource, desc, readable ? 1u : 0u, static_cast<UINT>(snapshot.Format),
                            static_cast<UINT>(snapshot.ViewDimension), static_cast<DWORD>(hr));
                    }
                };
                handleAttachment(args...);
            } else if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CreateConstantBufferView)>) {
                const auto handleCbv = [self](const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                                              D3D12_CPU_DESCRIPTOR_HANDLE dest) {
                    auto& phase = GetPhaseProfileCounters();
                    ScopedPhaseTimer cbvTimer(phase.cbvStageTicks, &phase.cbvStageCount);
                    D3D12_CONSTANT_BUFFER_VIEW_DESC snapshot{};
                    const bool readable = desc && pc_compat::detail::SehCopyCurrentProcessMemory(
                                                      &snapshot, desc, sizeof(snapshot));
                    // Scarlett startup (EXE+0x247927A) creates a null CBV by passing
                    // a zeroed {0, 0} descriptor; Desktop D3D12 uses nullptr for null CBVs.
                    const bool mockZeroNullCbv = ScarlettGraphicsMockEnabled() && readable &&
                                                 snapshot.BufferLocation == 0u && snapshot.SizeInBytes == 0u;
                    HRESULT hr = E_INVALIDARG;
                    if (desc && !readable) {
                        self->descriptors->Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
                    } else if (ScarlettGraphicsMockEnabled() && readable && snapshot.BufferLocation != 0u) {
                        // Stage readable title UMA constant buffers (including Xbox 16B/64B-aligned
                        // sizes such as 96B/128B/480B) into a 256B-aligned Desktop UPLOAD ring.
                        D3D12_CONSTANT_BUFFER_VIEW_DESC stagedDesc{};
                        if (self->srvBacking) {
                            hr = self->srvBacking->StageConstantBufferView(
                                snapshot.BufferLocation, snapshot.SizeInBytes, stagedDesc);
                        } else {
                            hr = E_NOINTERFACE;
                        }
                        if (SUCCEEDED(hr)) {
                            struct CbvDestMemoEntry {
                                const void* descriptors = nullptr;
                                SIZE_T destPtr = 0u;
                                D3D12_GPU_VIRTUAL_ADDRESS stagedGpuVa = 0ull;
                                UINT stagedSize = 0u;
                                UINT64 titleAddr = 0ull;
                                UINT titleSize = 0u;
                                const void* revMap = nullptr;
                                UINT64 revMapEpoch = 0ull;
                                UINT nativeBytesLen = 0u;
                                uint8_t nativeBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
                            };
                            constexpr size_t kCbvDestMemoSlots = 256u;
                            static thread_local std::array<CbvDestMemoEntry, kCbvDestMemoSlots> tlCbvDestMemo{};
                            const size_t memoIdx =
                                static_cast<size_t>((static_cast<UINT64>(dest.ptr) >> 5u) ^
                                                    (static_cast<UINT64>(dest.ptr) >> 13u)) &
                                (kCbvDestMemoSlots - 1u);
                            CbvDestMemoEntry& memo = tlCbvDestMemo[memoIdx];
                            const void* const curRevMap = self->descriptorReverseMap.get();
                            const UINT64 curRevEpoch = curRevMap
                                ? self->descriptorReverseMap->EvictionEpoch()
                                : 0ull;
                            D3D12_CPU_DESCRIPTOR_HANDLE nativeCpu{};
                            bool reusedSlot = false;
                            if (memo.descriptors == self->descriptors.get() &&
                                memo.destPtr == dest.ptr &&
                                memo.stagedGpuVa == stagedDesc.BufferLocation &&
                                memo.stagedSize == stagedDesc.SizeInBytes &&
                                memo.titleAddr == snapshot.BufferLocation &&
                                memo.titleSize == snapshot.SizeInBytes &&
                                memo.nativeBytesLen > 0u &&
                                self->descriptors->TryReuseIdenticalSrvSlot(
                                    dest.ptr, memo.nativeBytes, memo.nativeBytesLen, &nativeCpu)) {
                                reusedSlot = true;
                                hr = S_OK;
                                if (self->descriptorReverseMap && nativeCpu.ptr != 0u &&
                                    (memo.revMap != curRevMap || memo.revMapEpoch != curRevEpoch)) {
                                    pc_compat::DescriptorProvenance prov{};
                                    prov.kind = pc_compat::DescriptorProvenanceKind::Cbv;
                                    prov.titleDestCpuHandle = static_cast<UINT64>(dest.ptr);
                                    prov.nativeStagingCpuHandle = static_cast<UINT64>(nativeCpu.ptr);
                                    prov.cbvTitleAddr = snapshot.BufferLocation;
                                    prov.cbvTitleSize = snapshot.SizeInBytes;
                                    prov.cbvDesktopGpuVa = stagedDesc.BufferLocation;
                                    prov.cbvDesktopSize = stagedDesc.SizeInBytes;
                                    const UINT trackedBytes = self->descriptorReverseMap->DescriptorBytes();
                                    if (trackedBytes > 0u && memo.nativeBytesLen >= trackedBytes) {
                                        self->descriptorReverseMap->RecordFromBytes(
                                            memo.nativeBytes, trackedBytes, nativeCpu.ptr, prov);
                                    } else {
                                        self->descriptorReverseMap->RecordFromCpuSlot(nativeCpu.ptr, prov);
                                    }
                                    memo.revMap = curRevMap;
                                    memo.revMapEpoch = curRevEpoch;
                                }
                            }
                            if (!reusedSlot) {
                                uint8_t nativeBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
                                UINT nativeBytesLen = 0u;
                                hr = self->descriptors->CreateConstantBufferViewWithNativeCpu(
                                    &stagedDesc, dest, &nativeCpu,
                                    nativeBytes, static_cast<UINT>(sizeof(nativeBytes)), &nativeBytesLen,
                                    nullptr, snapshot.BufferLocation, snapshot.SizeInBytes);
                                if (SUCCEEDED(hr) && self->descriptorReverseMap && nativeCpu.ptr != 0u) {
                                    pc_compat::DescriptorProvenance prov{};
                                    prov.kind = pc_compat::DescriptorProvenanceKind::Cbv;
                                    prov.titleDestCpuHandle = static_cast<UINT64>(dest.ptr);
                                    prov.nativeStagingCpuHandle = static_cast<UINT64>(nativeCpu.ptr);
                                    prov.cbvTitleAddr = snapshot.BufferLocation;
                                    prov.cbvTitleSize = snapshot.SizeInBytes;
                                    prov.cbvDesktopGpuVa = stagedDesc.BufferLocation;
                                    prov.cbvDesktopSize = stagedDesc.SizeInBytes;
                                    const UINT trackedBytes = self->descriptorReverseMap->DescriptorBytes();
                                    if (trackedBytes > 0u && nativeBytesLen >= trackedBytes) {
                                        self->descriptorReverseMap->RecordFromBytes(
                                            nativeBytes, trackedBytes, nativeCpu.ptr, prov);
                                    } else {
                                        self->descriptorReverseMap->RecordFromCpuSlot(nativeCpu.ptr, prov);
                                    }
                                }
                                if (SUCCEEDED(hr) && nativeBytesLen > 0u &&
                                    nativeBytesLen <= pc_compat::kMaxTrackedDescriptorBytes) {
                                    memo.descriptors = self->descriptors.get();
                                    memo.destPtr = dest.ptr;
                                    memo.stagedGpuVa = stagedDesc.BufferLocation;
                                    memo.stagedSize = stagedDesc.SizeInBytes;
                                    memo.titleAddr = snapshot.BufferLocation;
                                    memo.titleSize = snapshot.SizeInBytes;
                                    memo.revMap = curRevMap;
                                    memo.revMapEpoch = curRevEpoch;
                                    memo.nativeBytesLen = nativeBytesLen;
                                    std::memcpy(memo.nativeBytes, nativeBytes, nativeBytesLen);
                                }
                            }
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
                    } else {
                        const D3D12_CONSTANT_BUFFER_VIEW_DESC* effectiveDesc =
                            (!desc || mockZeroNullCbv) ? nullptr : &snapshot;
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
            } else if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CreateShaderResourceView)>) {
                const auto handleSrv = [self](ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                              D3D12_CPU_DESCRIPTOR_HANDLE dest) {
                    auto& phase = GetPhaseProfileCounters();
                    ScopedPhaseTimer srvTimer(phase.srvWriteTicks, &phase.srvWriteCount);
                    D3D12_SHADER_RESOURCE_VIEW_DESC translated{};
                    const D3D12_SHADER_RESOURCE_VIEW_DESC* effectiveDesc = desc;
                    if (desc && FastSehCopyCurrentProcessMemory(&translated, desc, sizeof(translated))) {
                        if (ScarlettGraphicsMockEnabled()) {
                            const DXGI_FORMAT mapped = TranslateScarlettFormatToDesktop(
                                translated.Format, ScarlettFormatUse::ShaderResource);
                            if (mapped != translated.Format) {
                                translated.Format = mapped;
                            }
                        }
                        effectiveDesc = &translated;
                    }

                    D3D12_CPU_DESCRIPTOR_HANDLE nativeCpu{};
                    uint8_t nativeBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
                    UINT nativeBytesLen = 0u;
                    const HRESULT hr = self->descriptors->CreateShaderResourceViewWithNativeCpu(
                        resource, effectiveDesc, dest, &nativeCpu,
                        nativeBytes, static_cast<UINT>(sizeof(nativeBytes)), &nativeBytesLen);
                    if (SUCCEEDED(hr) && self->descriptorReverseMap && nativeCpu.ptr != 0u) {
                        auto* sr = pc_compat::ScarlettResource::TryFromResource(resource);
                        pc_compat::DescriptorProvenance prov{};
                        prov.kind = pc_compat::DescriptorProvenanceKind::Srv;
                        prov.titleDestCpuHandle = static_cast<UINT64>(dest.ptr);
                        prov.nativeStagingCpuHandle = static_cast<UINT64>(nativeCpu.ptr);
                        D3D12_RESOURCE_DESC rdesc{};
                        bool hasRdesc = false;
                        const bool postMat = (!sr || sr->IsMaterialized());
                        if (!postMat) {
                            prov.srvResource = nullptr;
                            prov.srvLazyHandle = sr->GetLazyHandle();
                            rdesc = sr->PlannedNativeDesc();
                            hasRdesc = true;
                        } else {
                            ID3D12Resource* unwrapped = pc_compat::ScarlettResource::UnwrapIfMaterialized(resource);
                            prov.srvResource = unwrapped;
                            if (unwrapped) {
                                rdesc = unwrapped->GetDesc();
                                hasRdesc = true;
                            }
                        }
                        if (hasRdesc) {
                            prov.srvWidth = static_cast<UINT>(
                                (std::min)(rdesc.Width, static_cast<UINT64>(UINT_MAX)));
                            prov.srvHeight = rdesc.Height;
                            prov.srvFormat = (effectiveDesc && effectiveDesc->Format != DXGI_FORMAT_UNKNOWN)
                                ? effectiveDesc->Format : rdesc.Format;
                        } else if (effectiveDesc && effectiveDesc->Format != DXGI_FORMAT_UNKNOWN) {
                            prov.srvFormat = effectiveDesc->Format;
                        }
                        if (effectiveDesc) {
                            prov.srvDimension = effectiveDesc->ViewDimension;
                            prov.srvComponentMapping = SanitizeSrvComponentMapping(
                                effectiveDesc->Shader4ComponentMapping);
                            switch (effectiveDesc->ViewDimension) {
                            case D3D12_SRV_DIMENSION_BUFFER:
                                prov.srvTitleFirstElement = effectiveDesc->Buffer.FirstElement;
                                prov.srvTitleNumElements = effectiveDesc->Buffer.NumElements;
                                prov.srvTitleStride = effectiveDesc->Buffer.StructureByteStride;
                                prov.srvBufferFlags = static_cast<UINT>(effectiveDesc->Buffer.Flags);
                                if (hasRdesc) {
                                    prov.srvTitleByteSize = rdesc.Width;
                                }
                                break;
                            case D3D12_SRV_DIMENSION_TEXTURE2D:
                                prov.srvMostDetailedMip = effectiveDesc->Texture2D.MostDetailedMip;
                                prov.srvMipLevels = effectiveDesc->Texture2D.MipLevels;
                                prov.srvMinLodClamp = effectiveDesc->Texture2D.ResourceMinLODClamp;
                                break;
                            case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
                                prov.srvMostDetailedMip = effectiveDesc->Texture2DArray.MostDetailedMip;
                                prov.srvMipLevels = effectiveDesc->Texture2DArray.MipLevels;
                                prov.srvMinLodClamp = effectiveDesc->Texture2DArray.ResourceMinLODClamp;
                                break;
                            case D3D12_SRV_DIMENSION_TEXTURECUBE:
                                prov.srvMostDetailedMip = effectiveDesc->TextureCube.MostDetailedMip;
                                prov.srvMipLevels = effectiveDesc->TextureCube.MipLevels;
                                prov.srvMinLodClamp = effectiveDesc->TextureCube.ResourceMinLODClamp;
                                break;
                            case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
                                prov.srvMostDetailedMip = effectiveDesc->TextureCubeArray.MostDetailedMip;
                                prov.srvMipLevels = effectiveDesc->TextureCubeArray.MipLevels;
                                prov.srvMinLodClamp = effectiveDesc->TextureCubeArray.ResourceMinLODClamp;
                                break;
                            default:
                                break;
                            }
                        } else {
                            prov.srvComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                            if (hasRdesc) {
                                switch (rdesc.Dimension) {
                                case D3D12_RESOURCE_DIMENSION_BUFFER:
                                    prov.srvDimension = D3D12_SRV_DIMENSION_BUFFER;
                                    prov.srvTitleByteSize = rdesc.Width;
                                    break;
                                case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
                                    prov.srvDimension = rdesc.DepthOrArraySize > 1u
                                        ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY
                                        : D3D12_SRV_DIMENSION_TEXTURE1D;
                                    break;
                                case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
                                    if (rdesc.SampleDesc.Count > 1u) {
                                        prov.srvDimension = rdesc.DepthOrArraySize > 1u
                                            ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY
                                            : D3D12_SRV_DIMENSION_TEXTURE2DMS;
                                    } else {
                                        prov.srvDimension = rdesc.DepthOrArraySize > 1u
                                            ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY
                                            : D3D12_SRV_DIMENSION_TEXTURE2D;
                                    }
                                    break;
                                case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
                                    prov.srvDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
                                    break;
                                default:
                                    break;
                                }
                            }
                        }
                        const UINT trackedBytes = self->descriptorReverseMap->DescriptorBytes();
                        if (trackedBytes > 0u && nativeBytesLen >= trackedBytes) {
                            self->descriptorReverseMap->RecordFromBytes(
                                nativeBytes, trackedBytes, nativeCpu.ptr, prov);
                        } else {
                            self->descriptorReverseMap->RecordFromCpuSlot(nativeCpu.ptr, prov);
                        }
                    }
                    if (FAILED(hr)) {
                        static std::atomic<UINT> failCount{0};
                        const UINT sample = failCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        if (sample <= 16u) {
                            D3D12_SHADER_RESOURCE_VIEW_DESC snapshot{};
                            const bool readable = desc && FastSehCopyCurrentProcessMemory(
                                                              &snapshot, desc, sizeof(snapshot));
                            pc_compat::Trace("[pc_compat] Scarlett typed descriptor op=CreateShaderResourceView "
                                             "dest=0x%llX resource=%p desc=%p readable=%u fmt=%u dim=%u -> 0x%08lX (sample %u/16)",
                                             static_cast<unsigned long long>(dest.ptr), resource, desc,
                                             readable ? 1u : 0u, static_cast<UINT>(snapshot.Format),
                                             static_cast<UINT>(snapshot.ViewDimension), static_cast<DWORD>(hr), sample);
                        }
                    }
                };
                handleSrv(args...);
            } else if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CreateUnorderedAccessView)>) {
                const auto handleUav = [self](ID3D12Resource* resource, ID3D12Resource* counter,
                                              const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                              D3D12_CPU_DESCRIPTOR_HANDLE dest) {
                    D3D12_UNORDERED_ACCESS_VIEW_DESC translated{};
                    bool hasDescSnap = false;
                    const D3D12_UNORDERED_ACCESS_VIEW_DESC* effectiveDesc = desc;
                    if (desc &&
                        FastSehCopyCurrentProcessMemory(&translated, desc, sizeof(translated))) {
                        hasDescSnap = true;
                        if (ScarlettGraphicsMockEnabled()) {
                            const DXGI_FORMAT mapped = TranslateScarlettFormatToDesktop(
                                translated.Format, ScarlettFormatUse::UnorderedAccess);
                            if (mapped != translated.Format) {
                                translated.Format = mapped;
                                effectiveDesc = &translated;
                            }
                        }
                    }
                    const HRESULT hr = ((*self->descriptors).*Translate)(resource, counter, effectiveDesc, dest);
                    if (SUCCEEDED(hr) && self->descriptorReverseMap) {
                        D3D12_CPU_DESCRIPTOR_HANDLE nativeCpu{};
                        if (SUCCEEDED(self->descriptors->ResolveCpu(
                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1, nativeCpu))) {
                            auto* sr = pc_compat::ScarlettResource::TryFromResource(resource);
                            pc_compat::DescriptorProvenance prov{};
                            prov.kind = pc_compat::DescriptorProvenanceKind::Uav;
                            prov.titleDestCpuHandle = static_cast<UINT64>(dest.ptr);
                            prov.nativeStagingCpuHandle = static_cast<UINT64>(nativeCpu.ptr);
                            D3D12_RESOURCE_DESC rdesc{};
                            bool hasRdesc = false;
                            const bool postMat = (!sr || sr->IsMaterialized());
                            if (!postMat) {
                                prov.srvResource = nullptr;
                                prov.srvLazyHandle = sr->GetLazyHandle();
                                rdesc = sr->PlannedNativeDesc();
                                hasRdesc = true;
                            } else {
                                ID3D12Resource* unwrapped =
                                    pc_compat::ScarlettResource::UnwrapIfMaterialized(resource);
                                prov.srvResource = unwrapped;
                                if (unwrapped) {
                                    rdesc = unwrapped->GetDesc();
                                    hasRdesc = true;
                                }
                            }
                            if (hasRdesc) {
                                prov.srvWidth = static_cast<UINT>(
                                    (std::min)(rdesc.Width, static_cast<UINT64>(UINT_MAX)));
                                prov.srvHeight = rdesc.Height;
                                prov.uavDepth = static_cast<UINT>(rdesc.DepthOrArraySize);
                                prov.srvFormat = (hasDescSnap && translated.Format != DXGI_FORMAT_UNKNOWN)
                                    ? translated.Format : rdesc.Format;
                            } else if (hasDescSnap && translated.Format != DXGI_FORMAT_UNKNOWN) {
                                prov.srvFormat = translated.Format;
                            }
                            if (hasDescSnap) {
                                prov.srvDimension = static_cast<D3D12_SRV_DIMENSION>(translated.ViewDimension);
                                switch (translated.ViewDimension) {
                                case D3D12_UAV_DIMENSION_BUFFER: {
                                    prov.uavDepth = 1u;
                                    prov.srvTitleFirstElement = translated.Buffer.FirstElement;
                                    prov.srvTitleNumElements = translated.Buffer.NumElements;
                                    prov.srvTitleStride = translated.Buffer.StructureByteStride;
                                    prov.srvBufferFlags = static_cast<UINT>(translated.Buffer.Flags);
                                    UINT elemBytes = 0u;
                                    if ((translated.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0) {
                                        elemBytes = 4u;
                                    } else if (translated.Buffer.StructureByteStride > 0u) {
                                        elemBytes = translated.Buffer.StructureByteStride;
                                    } else {
                                        elemBytes = pc_compat::srv_backing::TypedBufferElementBytes(prov.srvFormat);
                                    }
                                    if (elemBytes > 0u) {
                                        if (translated.Buffer.FirstElement <=
                                            (std::numeric_limits<UINT64>::max)() / static_cast<UINT64>(elemBytes)) {
                                            prov.srvResolvedOffsetBytes =
                                                translated.Buffer.FirstElement * static_cast<UINT64>(elemBytes);
                                        }
                                        const UINT64 span =
                                            static_cast<UINT64>(translated.Buffer.NumElements) *
                                            static_cast<UINT64>(elemBytes);
                                        prov.srvTitleByteSize = (span > 0ull)
                                            ? span
                                            : (hasRdesc ? rdesc.Width : 0ull);
                                    } else if (hasRdesc) {
                                        prov.srvTitleByteSize = rdesc.Width;
                                    }
                                    break;
                                }
                                case D3D12_UAV_DIMENSION_TEXTURE1D:
                                    prov.srvMostDetailedMip = translated.Texture1D.MipSlice;
                                    prov.srvMipLevels = 1u;
                                    break;
                                case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
                                    prov.srvMostDetailedMip = translated.Texture1DArray.MipSlice;
                                    prov.srvMipLevels = 1u;
                                    prov.uavFirstWSlice = translated.Texture1DArray.FirstArraySlice;
                                    prov.uavWSize = translated.Texture1DArray.ArraySize;
                                    break;
                                case D3D12_UAV_DIMENSION_TEXTURE2D:
                                    prov.srvMostDetailedMip = translated.Texture2D.MipSlice;
                                    prov.srvMipLevels = 1u;
                                    break;
                                case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
                                    prov.srvMostDetailedMip = translated.Texture2DArray.MipSlice;
                                    prov.srvMipLevels = 1u;
                                    prov.uavFirstWSlice = translated.Texture2DArray.FirstArraySlice;
                                    prov.uavWSize = translated.Texture2DArray.ArraySize;
                                    break;
                                case D3D12_UAV_DIMENSION_TEXTURE3D:
                                    prov.srvMostDetailedMip = translated.Texture3D.MipSlice;
                                    prov.srvMipLevels = 1u;
                                    prov.uavFirstWSlice = translated.Texture3D.FirstWSlice;
                                    prov.uavWSize = translated.Texture3D.WSize;
                                    break;
                                default:
                                    break;
                                }
                            } else if (hasRdesc) {
                                switch (rdesc.Dimension) {
                                case D3D12_RESOURCE_DIMENSION_BUFFER:
                                    prov.srvDimension = static_cast<D3D12_SRV_DIMENSION>(D3D12_UAV_DIMENSION_BUFFER);
                                    prov.srvTitleByteSize = rdesc.Width;
                                    prov.uavDepth = 1u;
                                    break;
                                case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
                                    prov.srvDimension = static_cast<D3D12_SRV_DIMENSION>(
                                        rdesc.DepthOrArraySize > 1u
                                            ? D3D12_UAV_DIMENSION_TEXTURE1DARRAY
                                            : D3D12_UAV_DIMENSION_TEXTURE1D);
                                    prov.srvMipLevels = 1u;
                                    if (rdesc.DepthOrArraySize > 1u) {
                                        prov.uavWSize = static_cast<UINT>(rdesc.DepthOrArraySize);
                                    }
                                    break;
                                case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
                                    prov.srvDimension = static_cast<D3D12_SRV_DIMENSION>(
                                        rdesc.DepthOrArraySize > 1u
                                            ? D3D12_UAV_DIMENSION_TEXTURE2DARRAY
                                            : D3D12_UAV_DIMENSION_TEXTURE2D);
                                    prov.srvMipLevels = 1u;
                                    if (rdesc.DepthOrArraySize > 1u) {
                                        prov.uavWSize = static_cast<UINT>(rdesc.DepthOrArraySize);
                                    }
                                    break;
                                case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
                                    prov.srvDimension = static_cast<D3D12_SRV_DIMENSION>(D3D12_UAV_DIMENSION_TEXTURE3D);
                                    prov.srvMipLevels = 1u;
                                    prov.uavFirstWSlice = 0u;
                                    prov.uavWSize = static_cast<UINT>(rdesc.DepthOrArraySize);
                                    break;
                                default:
                                    break;
                                }
                            }
                            self->descriptorReverseMap->RecordFromCpuSlot(nativeCpu.ptr, prov);
                        }
                    }
                    if (FAILED(hr)) {
                        static std::atomic<UINT> failCount{0};
                        const UINT sample = failCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        if (sample <= 16u) {
                            D3D12_UNORDERED_ACCESS_VIEW_DESC snapshot{};
                            const bool readable = desc && FastSehCopyCurrentProcessMemory(
                                                              &snapshot, desc, sizeof(snapshot));
                            pc_compat::Trace("[pc_compat] Scarlett typed descriptor op=CreateUnorderedAccessView "
                                             "dest=0x%llX resource=%p counter=%p desc=%p readable=%u fmt=%u dim=%u -> 0x%08lX (sample %u/16)",
                                             static_cast<unsigned long long>(dest.ptr), resource, counter, desc,
                                             readable ? 1u : 0u, static_cast<UINT>(snapshot.Format),
                                             static_cast<UINT>(snapshot.ViewDimension), static_cast<DWORD>(hr), sample);
                        }
                    }
                };
                handleUav(args...);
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
                        count, dest, src, type, ScarlettGraphicsMockEnabled());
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
        } else if (!ScarlettGraphicsMockEnabled()) {
            Call(self, args...);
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
