#include "translated_pipeline_library.h"
#include "translated_pso_internal.h"
#include "translated_root_signature_cache.h"
#include "pipeline_cache_file.h"
#include "../../common/runtime_context.h"

#include <dxgi1_4.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <limits>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pc_compat::translated_shader_cache {

namespace pso_internal {

thread_local ActiveCompileOutcome* g_activeCompileOutcome = nullptr;
thread_local bool g_backgroundSubmitLargeDeferred = false;
thread_local bool g_submitHeavyCompute = false;

namespace {

using pc_compat::runtime_context::IsTestProcess;

constexpr uint32_t kDefaultFramePsoWaitBudgetMs = 500u;
constexpr uint32_t kScreenPassPsoWaitBudgetMs = 2500u;
constexpr uint32_t kDefaultFrameComputePsoBudgetMs = 3000u;
constexpr uint32_t kMaxFramePsoWaitBudgetMs = 30000u;
constexpr uint32_t kDefaultHeldFrameLimitMs = 20000u;
constexpr ULONGLONG kFallbackBudgetWindowMs = 8000ull;
constexpr uint32_t kFallbackWindowMaxGrantMs = 4000u;
constexpr uint32_t kMaxFallbackRefreshesWithoutPresent = 2u;

struct BucketWallState {
    uint64_t spentUs = 0ull;
    uint32_t activeWaiters = 0u;
    Clock::time_point lastMark{};
};

std::mutex g_budgetWindowMutex;
BucketWallState g_normalGraphicsBudget{};
BucketWallState g_screenPassBudget{};
BucketWallState g_computeCompileBudget{};
uint64_t g_fallbackWindowSpentUs = 0ull;
uint32_t g_fallbackActiveWaiters = 0u;
Clock::time_point g_fallbackLastMark{};
ULONGLONG g_framePsoWaitLastResetMs = 0ull;
bool g_fallbackWindowActive = false;
uint32_t g_fallbackRefreshesSincePresent = 0u;
bool g_hasPresentMark = false;
Clock::time_point g_lastPresentTime{};

uint32_t ReadClampedEnvMs(const wchar_t* name, uint32_t defaultMs) noexcept
{
    wchar_t buf[32]{};
    const DWORD len = GetEnvironmentVariableW(
        name, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0u || len >= std::size(buf)) {
        return defaultMs;
    }
    wchar_t* end = nullptr;
    const unsigned long parsed = std::wcstoul(buf, &end, 10);
    if (end == buf) {
        return defaultMs;
    }
    return static_cast<uint32_t>((std::min)(
        parsed, static_cast<unsigned long>(kMaxFramePsoWaitBudgetMs)));
}

uint32_t ReadFramePsoWaitBudgetEnvMs() noexcept
{
    return ReadClampedEnvMs(L"PC_COMPAT_D3D12_PSO_WAIT_BUDGET_MS", kDefaultFramePsoWaitBudgetMs);
}

uint32_t ReadScreenPassPsoWaitBudgetEnvMs() noexcept
{
    return ReadClampedEnvMs(L"PC_COMPAT_D3D12_SCREEN_PSO_WAIT_BUDGET_MS", kScreenPassPsoWaitBudgetMs);
}

uint32_t ConfiguredScreenPassPsoWaitBudgetMs() noexcept
{
    if (IsTestProcess()) {
        return ReadScreenPassPsoWaitBudgetEnvMs();
    }
    static const uint32_t cached = ReadScreenPassPsoWaitBudgetEnvMs();
    return cached;
}

uint64_t EffectiveFramePsoWaitCapUs(bool screenPassPriority) noexcept
{
    const uint32_t baseMs = ConfiguredFramePsoWaitBudgetMs();
    if (baseMs == 0u) {
        return 0ull;
    }
    const uint32_t capMs = screenPassPriority
        ? (std::max)(baseMs, ConfiguredScreenPassPsoWaitBudgetMs())
        : baseMs;
    return static_cast<uint64_t>(capMs) * 1000ull;
}

uint64_t EffectiveFrameComputeCompileCapUs() noexcept
{
    const uint32_t capMs = ConfiguredFrameComputePsoBudgetMs();
    return static_cast<uint64_t>(capMs) * 1000ull;
}

BucketWallState& BucketStateLocked(PsoBudgetBucket bucket) noexcept
{
    switch (bucket) {
    case PsoBudgetBucket::ScreenPassGraphics:
        return g_screenPassBudget;
    case PsoBudgetBucket::ComputeCompile:
        return g_computeCompileBudget;
    case PsoBudgetBucket::NormalGraphics:
    default:
        return g_normalGraphicsBudget;
    }
}

uint64_t EffectiveBucketCapUs(PsoBudgetBucket bucket) noexcept
{
    switch (bucket) {
    case PsoBudgetBucket::ScreenPassGraphics:
        return EffectiveFramePsoWaitCapUs(true);
    case PsoBudgetBucket::ComputeCompile:
        return EffectiveFrameComputeCompileCapUs();
    case PsoBudgetBucket::NormalGraphics:
    default:
        return EffectiveFramePsoWaitCapUs(false);
    }
}

void AdvanceBucketLocked(BucketWallState& state, Clock::time_point now) noexcept
{
    if (state.activeWaiters > 0u) {
        if (now > state.lastMark) {
            state.spentUs += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(now - state.lastMark).count());
        }
        state.lastMark = now;
    }
}

void AdvanceFallbackLocked(Clock::time_point now) noexcept
{
    if (g_fallbackWindowActive && g_fallbackActiveWaiters > 0u) {
        if (now > g_fallbackLastMark) {
            g_fallbackWindowSpentUs += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(now - g_fallbackLastMark).count());
        }
        g_fallbackLastMark = now;
    }
}

void RefreshFallbackPsoWaitBudgetWindowLocked(ULONGLONG nowMs, Clock::time_point now) noexcept
{
    if (g_framePsoWaitLastResetMs == 0ull) {
        g_framePsoWaitLastResetMs = nowMs;
        return;
    }
    if (nowMs >= g_framePsoWaitLastResetMs &&
        (nowMs - g_framePsoWaitLastResetMs) >= kFallbackBudgetWindowMs) {
        if (g_fallbackRefreshesSincePresent >= kMaxFallbackRefreshesWithoutPresent) {
            return;
        }
        ++g_fallbackRefreshesSincePresent;
        g_fallbackWindowActive = true;
        g_normalGraphicsBudget.spentUs = 0ull;
        g_normalGraphicsBudget.lastMark = now;
        g_screenPassBudget.spentUs = 0ull;
        g_screenPassBudget.lastMark = now;
        g_computeCompileBudget.spentUs = 0ull;
        g_computeCompileBudget.lastMark = now;
        g_fallbackWindowSpentUs = 0ull;
        g_fallbackLastMark = now;
        g_framePsoWaitLastResetMs = nowMs;
    }
}

uint64_t RemainingHeldFrameRoomUsLocked(Clock::time_point now) noexcept
{
    const uint32_t limitMs = ConfiguredHeldFrameLimitMs();
    if (limitMs == 0u || !g_hasPresentMark) {
        return UINT64_MAX;
    }
    const uint64_t limitUs = static_cast<uint64_t>(limitMs) * 1000ull;
    const uint64_t heldUs = (now > g_lastPresentTime)
        ? static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(now - g_lastPresentTime).count())
        : 0ull;
    return (heldUs < limitUs) ? (limitUs - heldUs) : 0ull;
}

uint64_t ComputeRemainingBucketUsLocked(PsoBudgetBucket bucket, Clock::time_point now) noexcept
{
    const uint64_t capUs = EffectiveBucketCapUs(bucket);
    if (capUs == 0ull) {
        return 0ull;
    }
    auto& state = BucketStateLocked(bucket);
    AdvanceBucketLocked(state, now);
    AdvanceFallbackLocked(now);
    const uint64_t fallbackCapUs = static_cast<uint64_t>(kFallbackWindowMaxGrantMs) * 1000ull;
    const uint64_t effectiveCapUs = g_fallbackWindowActive ? (std::min)(capUs, fallbackCapUs) : capUs;
    uint64_t remUs = (state.spentUs < effectiveCapUs) ? (effectiveCapUs - state.spentUs) : 0ull;
    if (g_fallbackWindowActive && remUs > 0ull) {
        const uint64_t fbRem =
            (g_fallbackWindowSpentUs < fallbackCapUs) ? (fallbackCapUs - g_fallbackWindowSpentUs) : 0ull;
        remUs = (std::min)(remUs, fbRem);
    }
    const uint64_t heldRoomUs = RemainingHeldFrameRoomUsLocked(now);
    if (heldRoomUs < remUs) {
        remUs = heldRoomUs;
    }
    return remUs;
}

void ConsumeBucketBudgetDirectUs(PsoBudgetBucket bucket, uint64_t elapsedUs) noexcept
{
    if (elapsedUs == 0ull) {
        return;
    }
    const std::lock_guard lock(g_budgetWindowMutex);
    const auto now = Clock::now();
    auto& state = BucketStateLocked(bucket);
    if (state.activeWaiters > 0u) {
        AdvanceBucketLocked(state, now);
    } else {
        state.spentUs += elapsedUs;
    }
    if (g_fallbackWindowActive) {
        if (g_fallbackActiveWaiters > 0u) {
            AdvanceFallbackLocked(now);
        } else {
            g_fallbackWindowSpentUs += elapsedUs;
        }
    }
}

} // namespace

uint64_t ElapsedUs(Clock::time_point start) noexcept
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
}

bool ReadDefaultEnabledEnvBool(const wchar_t* name) noexcept
{
    wchar_t buf[16]{};
    const DWORD len = GetEnvironmentVariableW(
        name, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0u || len >= std::size(buf)) {
        return true;
    }
    return !(len == 1u && buf[0] == L'0');
}

uint32_t ConfiguredHeldFrameLimitMs() noexcept
{
    if (IsTestProcess()) {
        return ReadClampedEnvMs(L"PC_COMPAT_D3D12_HELD_FRAME_MS", kDefaultHeldFrameLimitMs);
    }
    static const uint32_t cached =
        ReadClampedEnvMs(L"PC_COMPAT_D3D12_HELD_FRAME_MS", kDefaultHeldFrameLimitMs);
    return cached;
}

uint64_t RemainingHeldFrameRoomUs() noexcept
{
    const std::lock_guard lock(g_budgetWindowMutex);
    return RemainingHeldFrameRoomUsLocked(Clock::now());
}

uint64_t RemainingBucketBudgetUs(PsoBudgetBucket bucket) noexcept
{
    const std::lock_guard lock(g_budgetWindowMutex);
    const auto now = Clock::now();
    RefreshFallbackPsoWaitBudgetWindowLocked(GetTickCount64(), now);
    return ComputeRemainingBucketUsLocked(bucket, now);
}

uint64_t BeginBucketWaitSlice(PsoBudgetBucket bucket, uint64_t maxWantUs) noexcept
{
    if (maxWantUs == 0ull) {
        return 0ull;
    }
    const std::lock_guard lock(g_budgetWindowMutex);
    const auto now = Clock::now();
    RefreshFallbackPsoWaitBudgetWindowLocked(GetTickCount64(), now);
    const uint64_t remUs = ComputeRemainingBucketUsLocked(bucket, now);
    if (remUs == 0ull) {
        return 0ull;
    }
    auto& state = BucketStateLocked(bucket);
    if (state.activeWaiters == 0u) {
        state.lastMark = now;
    }
    ++state.activeWaiters;
    if (g_fallbackActiveWaiters == 0u) {
        g_fallbackLastMark = now;
    }
    ++g_fallbackActiveWaiters;
    return (std::min)(remUs, maxWantUs);
}

void EndBucketWaitSlice(PsoBudgetBucket bucket) noexcept
{
    const std::lock_guard lock(g_budgetWindowMutex);
    const auto now = Clock::now();
    auto& state = BucketStateLocked(bucket);
    AdvanceBucketLocked(state, now);
    AdvanceFallbackLocked(now);
    if (state.activeWaiters > 0u) {
        --state.activeWaiters;
    }
    if (g_fallbackActiveWaiters > 0u) {
        --g_fallbackActiveWaiters;
    }
}

void RecordLibraryQueueWaitUs(TranslatedPipelineLibrary* lib, uint64_t elapsedUs) noexcept
{
    if (lib) {
        lib->RecordQueueWaitUs(elapsedUs);
    }
}

void RecordLibraryPrepareUs(TranslatedPipelineLibrary* lib, uint64_t elapsedUs) noexcept
{
    if (lib) {
        lib->RecordPrepareUs(elapsedUs);
    }
}

void RecordLibraryColdCompileUs(TranslatedPipelineLibrary* lib, uint64_t elapsedUs) noexcept
{
    if (lib) {
        lib->RecordColdCompileUs(elapsedUs);
    }
}

void RecordLibraryMemoryThrottleUs(TranslatedPipelineLibrary* lib, uint64_t elapsedUs) noexcept
{
    if (lib) {
        lib->RecordMemoryThrottleUs(elapsedUs);
    }
}

} // namespace pso_internal

namespace {

using Microsoft::WRL::ComPtr;
using Clock = pso_internal::Clock;
using pc_compat::runtime_context::IsTestProcess;

constexpr auto kSaveInterval = std::chrono::seconds(20);
constexpr size_t kMaxWarmGfxPairs = 8192u;
constexpr size_t kMaxWarmGfxFileBytes = 2u * 1024u * 1024u;
constexpr size_t kMaxActiveDedupEntries = 16384u;

struct AtomicStageTiming {
    std::atomic<uint64_t> count{0ull};
    std::atomic<uint64_t> totalUs{0ull};
    std::atomic<uint64_t> maxUs{0ull};

    void Record(uint64_t us) noexcept
    {
        count.fetch_add(1ull, std::memory_order_relaxed);
        totalUs.fetch_add(us, std::memory_order_relaxed);
        uint64_t cur = maxUs.load(std::memory_order_relaxed);
        while (us > cur && !maxUs.compare_exchange_weak(cur, us, std::memory_order_relaxed)) {
        }
    }

    [[nodiscard]] PsoStageTimingStats Snapshot() const noexcept
    {
        return {
            count.load(std::memory_order_relaxed),
            totalUs.load(std::memory_order_relaxed),
            maxUs.load(std::memory_order_relaxed)
        };
    }
};

// PackCache::PrimeStaticSamplers() deterministically populates the driver's
// process-local static sampler table in canonical pack order at device startup
// (matching VIctory-NVIDIA/pipeline/samplers.rs), so cross-process .psolib
// reuse for static-sampler PSOs is safe on all verified adapters (including
// NVIDIA) unless explicitly disabled via PC_COMPAT_D3D12_STATIC_SAMPLER_DISK_CACHE=0
// (or legacy PC_COMPAT_D3D12_PSOLIB_STATIC_SAMPLERS=0).
bool IsStaticSamplerDiskCacheAllowedForVendor(uint32_t vendorId) noexcept
{
    if (vendorId == 0u) {
        return false;
    }
    const auto readEnv = []() noexcept {
        return pso_internal::ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_STATIC_SAMPLER_DISK_CACHE") &&
               pso_internal::ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PSOLIB_STATIC_SAMPLERS");
    };
    if (IsTestProcess()) {
        return readEnv();
    }
    static const bool allow = readEnv();
    return allow;
}

bool IsHostRamLimitedForShards() noexcept
{
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (!GlobalMemoryStatusEx(&memory)) {
        return false;
    }
    constexpr uint64_t kLimitedPhysBytes = 16ull * 1024ull * 1024ull * 1024ull;
    return memory.ullTotalPhys <= kLimitedPhysBytes;
}

// Configurable read-only ID3D12PipelineLibrary1 shard count. Spreading loads
// across multiple read-only libraries created over the same mapped snapshot
// bytes avoids single-library driver mutex serialization (VIctory-NVIDIA
// pipeline/library.rs::shards).
uint32_t ResolveConfiguredLibraryShardCount() noexcept
{
    auto compute = []() noexcept -> uint32_t {
        wchar_t buf[16]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_PSOLIB_SHARDS", buf, static_cast<DWORD>(std::size(buf)));
        if (len > 0u && len < std::size(buf)) {
            wchar_t* end = nullptr;
            const unsigned long parsed = std::wcstoul(buf, &end, 10);
            if (end && *end == L'\0' && parsed >= 1ul) {
                return static_cast<uint32_t>(std::clamp(parsed, 1ul, 16ul));
            }
        }
        const unsigned hw = std::thread::hardware_concurrency();
        if (IsHostRamLimitedForShards() || hw < 8u) {
            return 1u;
        }
        return (hw >= 16u) ? 4u : 2u;
    };
    if (IsTestProcess()) {
        return compute();
    }
    static const uint32_t cached = compute();
    return cached;
}

HRESULT LastErrorHr() noexcept
{
    return HRESULT_FROM_WIN32(GetLastError());
}

struct FileHandle {
    HANDLE value = nullptr;
    ~FileHandle()
    {
        if (value && value != INVALID_HANDLE_VALUE) {
            CloseHandle(value);
        }
    }
    FileHandle() = default;
    FileHandle(const FileHandle&) = delete;
    FileHandle& operator=(const FileHandle&) = delete;
};

struct MappedFile {
    FileHandle file;
    FileHandle mapping;
    std::byte* data = nullptr;
    size_t size = 0;

    ~MappedFile()
    {
        if (data) {
            UnmapViewOfFile(data);
        }
    }

    HRESULT Map(bool writable) noexcept
    {
        mapping.value = CreateFileMappingW(file.value, nullptr,
            writable ? PAGE_READWRITE : PAGE_READONLY, 0, 0, nullptr);
        if (!mapping.value) {
            return LastErrorHr();
        }
        data = static_cast<std::byte*>(
            MapViewOfFile(mapping.value, writable ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, size));
        return data ? S_OK : LastErrorHr();
    }
};

std::unique_ptr<MappedFile> OpenSnapshot(const std::filesystem::path& path)
{
    auto mapped = std::make_unique<MappedFile>();
    // Keep this handle and the view alive together through every future rename.
    mapped->file.value = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    LARGE_INTEGER length{};
    if (mapped->file.value == INVALID_HANDLE_VALUE ||
        !GetFileSizeEx(mapped->file.value, &length) ||
        length.QuadPart <= static_cast<LONGLONG>(sizeof(PipelineCacheHeader)) ||
        static_cast<uint64_t>(length.QuadPart) > (std::numeric_limits<size_t>::max)()) {
        return {};
    }
    mapped->size = static_cast<size_t>(length.QuadPart);
    return SUCCEEDED(mapped->Map(false)) ? std::move(mapped) : nullptr;
}

struct TemporaryFile {
    std::filesystem::path path;
    bool ownsFile = false;

    ~TemporaryFile()
    {
        if (ownsFile) {
            DeleteFileW(path.c_str());
        }
    }
};

HRESULT PublishSnapshot(const std::filesystem::path& temp, const std::filesystem::path& target)
{
    if (MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return S_OK;
    }
    const HRESULT moveHr = LastErrorHr();
    if (moveHr != HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) &&
        moveHr != HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION)) {
        return moveHr;
    }

    // Legacy replacement can refuse an open destination even with delete
    // sharing. POSIX replacement preserves existing handles to the old file.
    FileHandle file;
    file.value = CreateFileW(temp.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file.value == INVALID_HANDLE_VALUE) {
        return LastErrorHr();
    }
    const size_t nameBytes = target.native().size() * sizeof(wchar_t);
    const size_t infoBytes = sizeof(FILE_RENAME_INFO) + nameBytes;
    if (infoBytes > MAXDWORD) {
        return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
    }
    std::vector<std::byte> storage(infoBytes);
    auto* info = ::new (storage.data()) FILE_RENAME_INFO{};
    info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    info->FileNameLength = static_cast<DWORD>(nameBytes);
    std::memcpy(storage.data() + offsetof(FILE_RENAME_INFO, FileName), target.c_str(), nameBytes);
    return SetFileInformationByHandle(file.value, FileRenameInfoEx, info, static_cast<DWORD>(infoBytes))
        ? S_OK : LastErrorHr();
}

bool IsStaleLibrary(HRESULT hr) noexcept
{
    return hr == D3D12_ERROR_DRIVER_VERSION_MISMATCH || hr == D3D12_ERROR_ADAPTER_NOT_FOUND ||
        hr == E_INVALIDARG;
}

struct PipelineNameHash {
    using is_transparent = void;

    size_t operator()(std::wstring_view name) const noexcept
    {
        return std::hash<std::wstring_view>{}(name);
    }
};

uint64_t HashBytes64(uint64_t h, const void* data, size_t len) noexcept
{
    if (!data || len == 0u) {
        return h;
    }
    return detail::Fnv1a64Update(h, data, len);
}

uint64_t HashBytecode64(uint64_t h, const D3D12_SHADER_BYTECODE& bc) noexcept
{
    h = HashBytes64(h, &bc.BytecodeLength, sizeof(bc.BytecodeLength));
    if (bc.pShaderBytecode && bc.BytecodeLength > 0u) {
        h = HashBytes64(h, bc.pShaderBytecode, bc.BytecodeLength);
    }
    return h;
}

uint64_t FinalizeFingerprint(uint64_t h) noexcept
{
    return h == 0ull ? 1ull : h;
}

constexpr size_t AlignUpPtr(size_t value, size_t alignment) noexcept
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

template <typename T>
bool AdvanceStreamSubobject(const std::byte* base, size_t totalBytes, size_t& offset,
                            uint64_t& hash) noexcept
{
    const size_t payloadOff = AlignUpPtr(sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE), alignof(T));
    const size_t step = AlignUpPtr(payloadOff + sizeof(T), alignof(void*));
    if (step > totalBytes - offset) {
        return false;
    }
    const std::byte* payload = base + offset + payloadOff;
    if constexpr (std::is_same_v<T, D3D12_SHADER_BYTECODE>) {
        D3D12_SHADER_BYTECODE bc{};
        std::memcpy(&bc, payload, sizeof(bc));
        hash = HashBytecode64(hash, bc);
    } else if constexpr (std::is_same_v<T, D3D12_INPUT_LAYOUT_DESC>) {
        D3D12_INPUT_LAYOUT_DESC layout{};
        std::memcpy(&layout, payload, sizeof(layout));
        hash = HashBytes64(hash, &layout.NumElements, sizeof(layout.NumElements));
        for (UINT i = 0u; i < layout.NumElements && layout.pInputElementDescs; ++i) {
            const auto& e = layout.pInputElementDescs[i];
            if (e.SemanticName) {
                hash = HashBytes64(hash, e.SemanticName, std::strlen(e.SemanticName));
            }
            hash = HashBytes64(hash, &e.SemanticIndex, sizeof(e.SemanticIndex));
            hash = HashBytes64(hash, &e.Format, sizeof(e.Format));
            hash = HashBytes64(hash, &e.InputSlot, sizeof(e.InputSlot));
            hash = HashBytes64(hash, &e.AlignedByteOffset, sizeof(e.AlignedByteOffset));
            hash = HashBytes64(hash, &e.InputSlotClass, sizeof(e.InputSlotClass));
            hash = HashBytes64(hash, &e.InstanceDataStepRate, sizeof(e.InstanceDataStepRate));
        }
    } else if constexpr (std::is_same_v<T, D3D12_DEPTH_STENCIL_DESC2>) {
        D3D12_DEPTH_STENCIL_DESC2 state{};
        std::memcpy(&state, payload, sizeof(state));
        const auto hashField = [&](const auto& field) {
            hash = HashBytes64(hash, &field, sizeof(field));
        };
        // The two face descriptors have padding after their masks.
        hashField(state.DepthEnable);
        hashField(state.DepthWriteMask);
        hashField(state.DepthFunc);
        hashField(state.StencilEnable);
        for (const auto* face : {&state.FrontFace, &state.BackFace}) {
            hashField(face->StencilFailOp);
            hashField(face->StencilDepthFailOp);
            hashField(face->StencilPassOp);
            hashField(face->StencilFunc);
            hashField(face->StencilReadMask);
            hashField(face->StencilWriteMask);
        }
        hashField(state.DepthBoundsTestEnable);
    } else {
        hash = HashBytes64(hash, payload, sizeof(T));
    }
    offset += step;
    return true;
}

bool ParseHexSha256(std::string_view hex, std::array<uint8_t, 32>& out) noexcept
{
    if (hex.size() != 64u) {
        return false;
    }
    auto nibble = [](char c) noexcept -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0u; i < 32u; ++i) {
        const int hi = nibble(hex[2u * i]);
        const int lo = nibble(hex[2u * i + 1u]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

std::string ComputeUsageKey(const std::array<uint8_t, 32>& sha)
{
    static constexpr char hex[] = "0123456789abcdef";
    std::string key;
    key.reserve(64u);
    for (auto b : sha) {
        key.push_back(hex[b >> 4u]);
        key.push_back(hex[b & 15u]);
    }
    return key;
}

struct PrimaryTelemetryRegistry {
    std::mutex mutex;
    std::weak_ptr<TranslatedPipelineLibrary> library;
    std::weak_ptr<AsyncPsoCompiler> compiler;
};

PrimaryTelemetryRegistry& GlobalPrimaryTelemetryRegistry() noexcept
{
    static PrimaryTelemetryRegistry reg;
    return reg;
}

} // namespace

// Shared persisted usage book. Loading is immutable; observations are flushed
// independently of large driver-library snapshots, including during a compile stall.
struct WarmPipelineUsageBook {
    std::filesystem::path path;
    std::unordered_set<std::string> loaded; // Immutable after Open().
    std::mutex mutex;
    std::unordered_set<std::string> observed; // Protected by mutex.
    uint64_t generation = 0; // Protected by mutex.
    std::mutex saveMutex;
    uint64_t savedGeneration = 0; // Protected by saveMutex.

    void Load() noexcept
    try
    {
        if (path.empty()) {
            return;
        }
        FileHandle file;
        file.value = CreateFileW(
            path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file.value == INVALID_HANDLE_VALUE) {
            return;
        }
        LARGE_INTEGER length{};
        if (!GetFileSizeEx(file.value, &length) || length.QuadPart <= 0 ||
            static_cast<uint64_t>(length.QuadPart) > kMaxWarmGfxFileBytes) {
            return;
        }
        std::string content(static_cast<size_t>(length.QuadPart), '\0');
        DWORD totalRead = 0u;
        while (totalRead < content.size()) {
            DWORD chunk = 0u;
            if (!ReadFile(file.value, content.data() + totalRead,
                          static_cast<DWORD>(content.size() - totalRead), &chunk, nullptr) ||
                chunk == 0u) {
                break;
            }
            totalRead += chunk;
        }
        content.resize(totalRead);
        size_t pos = 0u;
        while (pos < content.size() && loaded.size() < kMaxWarmGfxPairs) {
            size_t eol = content.find('\n', pos);
            if (eol == std::string::npos) {
                eol = content.size();
            }
            size_t end = eol;
            while (end > pos && (content[end - 1u] == '\r' || content[end - 1u] == ' ' || content[end - 1u] == '\t')) {
                --end;
            }
            size_t start = pos;
            while (start < end && (content[start] == ' ' || content[start] == '\t')) {
                ++start;
            }
            if (end > start && (end - start) <= 256u) {
                bool validAscii = true;
                for (size_t i = start; i < end; ++i) {
                    const unsigned char c = static_cast<unsigned char>(content[i]);
                    if (c < 0x21u || c > 0x7Eu) {
                        validAscii = false;
                        break;
                    }
                }
                if (validAscii) {
                    std::string line = content.substr(start, end - start);
                    loaded.insert(line);
                    observed.insert(std::move(line));
                }
            }
            pos = (eol < content.size()) ? (eol + 1u) : content.size();
        }
    }
    catch (...) {
    }

    HRESULT Save() noexcept
    try
    {
        const std::lock_guard saveLock(saveMutex);
        if (path.empty()) {
            return S_FALSE;
        }
        std::vector<std::string> lines;
        uint64_t writtenGen = 0;
        {
            const std::lock_guard lock(mutex);
            if (generation == savedGeneration) {
                return S_FALSE;
            }
            writtenGen = generation;
            lines.reserve(observed.size());
            for (const auto& entry : observed) {
                lines.push_back(entry);
            }
        }
        std::sort(lines.begin(), lines.end());
        std::string payload;
        payload.reserve(lines.size() * 136u);
        for (const auto& line : lines) {
            payload.append(line);
            payload.push_back('\n');
        }
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        if (error) {
            return HRESULT_FROM_WIN32(error.value());
        }
        static std::atomic<uint64_t> warmTempSeq{0};
        TemporaryFile temp;
        temp.path = path;
        temp.path += L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
            std::to_wstring(GetTickCount64()) + L"." +
            std::to_wstring(warmTempSeq.fetch_add(1, std::memory_order_relaxed)) + L".tmp";
        {
            FileHandle out;
            out.value = CreateFileW(
                temp.path.c_str(), GENERIC_WRITE, 0,
                nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (out.value == INVALID_HANDLE_VALUE) {
                return LastErrorHr();
            }
            temp.ownsFile = true;
            size_t written = 0u;
            while (written < payload.size()) {
                const DWORD toWrite = static_cast<DWORD>(
                    (std::min)(payload.size() - written, static_cast<size_t>(MAXDWORD)));
                DWORD chunk = 0u;
                if (!WriteFile(out.value, payload.data() + written, toWrite, &chunk, nullptr) ||
                    chunk == 0u) {
                    return LastErrorHr();
                }
                written += chunk;
            }
            if (!FlushFileBuffers(out.value)) {
                return LastErrorHr();
            }
        }
        const HRESULT pubHr = PublishSnapshot(temp.path, path);
        if (FAILED(pubHr)) {
            return pubHr;
        }
        temp.ownsFile = false;
        savedGeneration = writtenGen;
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    catch (...) {
        return E_FAIL;
    }

    bool Contains(const std::string& key) const noexcept { return loaded.contains(key); }

    void Note(std::string key, bool persistNow = false) noexcept
    try
    {
        if (key.empty() || Contains(key)) {
            return;
        }
        {
            const std::lock_guard lock(mutex);
            if (observed.size() >= kMaxWarmGfxPairs || !observed.emplace(key).second) {
                return;
            }
            ++generation;
        }
        if (!persistNow || path.empty()) {
            return;
        }
        const std::lock_guard saveLock(saveMutex);
        FileHandle file;
        file.value = CreateFileW(path.c_str(), FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file.value != INVALID_HANDLE_VALUE) {
            key.push_back('\n');
            DWORD written = 0u;
            (void)WriteFile(file.value, key.data(), static_cast<DWORD>(key.size()), &written, nullptr);
        }
    }
    catch (...) {
    }
};

struct TranslatedPipelineLibrary::Impl {
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    struct CachedPsoEntry {
        uint64_t descFingerprint = 0ull;
        ComPtr<ID3D12PipelineState> pso;
    };

    struct alignas(64) LoadShard {
        std::mutex mutex;
        std::unordered_map<std::wstring, CachedPsoEntry, PipelineNameHash, std::equal_to<>> activePsos;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    std::filesystem::path path;
    PipelineCacheHeader header;
    HRESULT status = E_INVALIDARG;
    bool staticSamplerDiskCacheAllowed = false;
    bool warmOnDisk = false;
    // Declaration order is safety-critical: D3D12 borrows the mapped snapshot
    // memory for the lifetime of library and readOnlyShards, so snapshot MUST
    // be declared before them so it is unmapped AFTER they are released.
    std::unique_ptr<MappedFile> snapshot;
    ComPtr<ID3D12PipelineLibrary1> library;
    std::vector<ComPtr<ID3D12PipelineLibrary1>> readOnlyShards;
    std::shared_mutex libraryMutex;
    std::array<LoadShard, 128> loadShards;
    std::unordered_set<std::wstring, PipelineNameHash, std::equal_to<>> names;
    std::mutex pendingStoresMutex;
    std::unordered_map<std::wstring, ComPtr<ID3D12PipelineState>, PipelineNameHash, std::equal_to<>> pendingStores;
    uint64_t generation = 0; // Protected by libraryMutex.
    std::mutex saveMutex;
    uint64_t savedGeneration = 0; // Protected by saveMutex.
    Clock::time_point lastSaveAttempt = Clock::time_point::min();
    std::atomic<uint64_t> loadedCount{0};
    std::atomic<uint64_t> storedCount{0};
    std::atomic<uint64_t> compileMissCount{0};
    std::atomic<uint64_t> saveCount{0};
    std::atomic<uint64_t> blobBytes{0};
    std::atomic<uint64_t> totalLoadUs{0};
    std::atomic<uint64_t> totalCompileUs{0};
    std::atomic<uint64_t> lazyRegisteredCount{0};
    std::atomic<uint64_t> lazyMaterializedCount{0};
    std::atomic<uint64_t> lazyCacheHitCount{0};
    std::atomic<uint64_t> lazyDedupHitCount{0};
    std::atomic<uint64_t> activeDedupEntries{0};
    std::atomic<uint64_t> inFlightCoalescedCount{0};
    std::atomic<uint64_t> prewarmSubmittedCount{0};
    std::atomic<uint64_t> prewarmCompletedCount{0};
    AtomicStageTiming queueWaitTiming;
    AtomicStageTiming prepareTiming;
    AtomicStageTiming cacheLoadTiming;
    AtomicStageTiming coldCompileTiming;
    AtomicStageTiming memoryThrottleTiming;
    WarmPipelineUsageBook warmCompute;
    WarmPipelineUsageBook slowCompute;

    [[nodiscard]] bool IsWarmServing() const noexcept
    {
        if (!warmOnDisk) {
            return false;
        }
        const uint64_t loaded = loadedCount.load(std::memory_order_relaxed);
        const uint64_t misses = compileMissCount.load(std::memory_order_relaxed);
        if (loaded == 0ull) {
            return misses < 4ull;
        }
        return misses * 4ull <= loaded;
    }

    void Open(ID3D12Device* device, const std::filesystem::path& directory,
              uint64_t driverVersion, uint32_t flags, bool openExisting)
    {
        if (!device || directory.empty()) {
            return;
        }
        // Key both filename and PCPL v5 header on reboot-stable PCI hardware
        // IDs + UMD driver version rather than the volatile per-boot DXGI LUID.
        const LUID luid = device->GetAdapterLuid();
        const auto adapter = QueryStablePipelineAdapterIdentity(luid);
        const uint64_t effectiveDriverVersion =
            driverVersion != 0u ? driverVersion : adapter.driverVersion;
        header = MakeStablePipelineCacheHeader(adapter, effectiveDriverVersion, flags);
        const uint64_t stableAdapterHash = ExtractStableAdapterHash(header);
        staticSamplerDiskCacheAllowed = IsStaticSamplerDiskCacheAllowedForVendor(adapter.vendorId);
        const std::wstring name = FormatStablePipelineLibraryFileName(stableAdapterHash);
        std::error_code error;
        path = std::filesystem::absolute(directory / name, error);
        if (error) {
            status = HRESULT_FROM_WIN32(error.value());
            return;
        }
        // Sweep orphaned .psolib.<dead-pid>.*.tmp snapshots left by crashed runs.
        (void)SweepStalePipelineLibraryTempFiles(path.parent_path());
        warmCompute.path = path.parent_path() / L"warm_compute_psos.txt";
        slowCompute.path = path.parent_path() / L"slow_compute_psos.txt";
        warmCompute.Load();
        slowCompute.Load();
        ComPtr<ID3D12Device1> device1;
        status = device->QueryInterface(IID_PPV_ARGS(device1.GetAddressOf()));
        if (FAILED(status)) {
            return;
        }
        if (openExisting) {
            snapshot = OpenSnapshot(path);
        }
        if (snapshot) {
            PipelineCacheHeader saved{};
            std::memcpy(&saved, snapshot->data, sizeof(saved));
            const auto* payload = snapshot->data + sizeof(saved);
            const size_t bytes = snapshot->size - sizeof(saved);
            if (ValidateStablePipelineCache(saved, header, payload, bytes)) {
                status = device1->CreatePipelineLibrary(payload, bytes, IID_PPV_ARGS(library.GetAddressOf()));
                if (SUCCEEDED(status)) {
                    warmOnDisk = true;
                    blobBytes.store(bytes, std::memory_order_relaxed);
                    // Create additional read-only library shards over the same
                    // mapped bytes so concurrent cache-load workers do not
                    // serialize inside one ID3D12PipelineLibrary1 instance.
                    const uint32_t targetShards = ResolveConfiguredLibraryShardCount();
                    if (targetShards > 1u) {
                        readOnlyShards.reserve(targetShards - 1u);
                        for (uint32_t s = 1u; s < targetShards; ++s) {
                            ComPtr<ID3D12PipelineLibrary1> shardLib;
                            if (SUCCEEDED(device1->CreatePipelineLibrary(
                                    payload, bytes, IID_PPV_ARGS(shardLib.GetAddressOf()))) &&
                                shardLib) {
                                readOnlyShards.push_back(std::move(shardLib));
                            } else {
                                break;
                            }
                        }
                    }
                    return;
                }
                library.Reset();
                readOnlyShards.clear();
                if (!IsStaleLibrary(status)) {
                    snapshot.reset();
                    return;
                }
            }
            snapshot.reset();
        }
        status = device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(library.GetAddressOf()));
    }

    template <typename Load>
    HRESULT TryLoad(const wchar_t* name, uint64_t descFingerprint, REFIID iid,
                    void** out, Load&& load, bool* outFromDedup)
    {
        if (outFromDedup) {
            *outFromDedup = false;
        }
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (!name || !name[0]) {
            return E_INVALIDARG;
        }
        if (FAILED(status)) {
            return status;
        }
        const std::wstring_view key(name);
        const size_t keyHash = PipelineNameHash{}(key);
        const size_t slot = keyHash % loadShards.size();
        const auto start = Clock::now();
        auto& shard = loadShards[slot];
        const std::lock_guard nameLock(shard.mutex);
        if (descFingerprint != 0ull) {
            const auto it = shard.activePsos.find(key);
            if (it != shard.activePsos.end() && it->second.pso &&
                it->second.descFingerprint == descFingerprint) {
                const HRESULT qiHr = it->second.pso->QueryInterface(iid, out);
                if (SUCCEEDED(qiHr) && *out) {
                    const uint64_t elapsed = pso_internal::ElapsedUs(start);
                    loadedCount.fetch_add(1, std::memory_order_relaxed);
                    lazyDedupHitCount.fetch_add(1, std::memory_order_relaxed);
                    if (outFromDedup) {
                        *outFromDedup = true;
                    }
                    totalLoadUs.fetch_add(elapsed, std::memory_order_relaxed);
                    cacheLoadTiming.Record(elapsed);
                    return S_OK;
                }
                *out = nullptr;
            }
        }
        if (!CanUseDiskLibraryForPsoCacheKey(key, staticSamplerDiskCacheAllowed)) {
            const uint64_t elapsed = pso_internal::ElapsedUs(start);
            totalLoadUs.fetch_add(elapsed, std::memory_order_relaxed);
            cacheLoadTiming.Record(elapsed);
            return E_INVALIDARG;
        }
        HRESULT hr = E_INVALIDARG;
        {
            const std::shared_lock libraryLock(libraryMutex);
            if (!snapshot && !names.contains(key)) {
                hr = E_INVALIDARG;
            } else {
                const size_t totalShards = 1u + readOnlyShards.size();
                const size_t shardIdx = (totalShards > 1u) ? (keyHash % totalShards) : 0u;
                if (shardIdx == 0u) {
                    hr = load(library.Get());
                } else {
                    hr = load(readOnlyShards[shardIdx - 1u].Get());
                    if ((FAILED(hr) || !*out) && names.contains(key)) {
                        *out = nullptr;
                        hr = load(library.Get());
                    }
                }
            }
        }
        if (SUCCEEDED(hr) && *out) {
            loadedCount.fetch_add(1, std::memory_order_relaxed);
            if (descFingerprint != 0ull &&
                activeDedupEntries.load(std::memory_order_relaxed) < kMaxActiveDedupEntries) {
                ComPtr<ID3D12PipelineState> pso;
                if (IsEqualIID(iid, __uuidof(ID3D12PipelineState))) {
                    pso = static_cast<ID3D12PipelineState*>(*out);
                } else {
                    (void)static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(pso.GetAddressOf()));
                }
                if (pso) {
                    const auto [it, inserted] = shard.activePsos.try_emplace(
                        std::wstring(key), CachedPsoEntry{descFingerprint, std::move(pso)});
                    if (inserted) {
                        activeDedupEntries.fetch_add(1, std::memory_order_relaxed);
                    } else if (!it->second.pso) {
                        it->second = CachedPsoEntry{descFingerprint, std::move(pso)};
                    }
                }
            }
        }
        const uint64_t elapsed = pso_internal::ElapsedUs(start);
        totalLoadUs.fetch_add(elapsed, std::memory_order_relaxed);
        cacheLoadTiming.Record(elapsed);
        return hr;
    }

    void RememberDedupPso(const wchar_t* name, ID3D12PipelineState* pso, uint64_t descFingerprint) noexcept
    try
    {
        if (!name || !name[0] || !pso || descFingerprint == 0ull ||
            activeDedupEntries.load(std::memory_order_relaxed) >= kMaxActiveDedupEntries) {
            return;
        }
        const std::wstring_view key(name);
        const size_t slot = PipelineNameHash{}(key) % loadShards.size();
        auto& shard = loadShards[slot];
        const std::lock_guard lock(shard.mutex);
        const auto [it, inserted] = shard.activePsos.try_emplace(
            std::wstring(key), CachedPsoEntry{descFingerprint, pso});
        if (inserted) {
            activeDedupEntries.fetch_add(1, std::memory_order_relaxed);
        } else if (it->second.descFingerprint == descFingerprint && !it->second.pso) {
            it->second.pso = pso;
        }
    }
    catch (...) {
    }

    // libraryMutex must be held exclusively by the caller.
    HRESULT StoreLocked(const wchar_t* name, ID3D12PipelineState* pso)
    {
        const auto [entry, inserted] = names.emplace(name);
        if (!inserted) return S_FALSE;
        const HRESULT hr = library->StorePipeline(name, pso);
        if (SUCCEEDED(hr)) {
            ++generation;
            storedCount.fetch_add(1, std::memory_order_relaxed);
        } else if (hr == DXGI_ERROR_ALREADY_EXISTS || hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)) {
            return S_FALSE;
        } else {
            names.erase(entry);
            if (hr == E_INVALIDARG) return S_FALSE;
        }
        return hr;
    }

    void DrainPendingStores() noexcept
    try
    {
        decltype(pendingStores) pending;
        {
            const std::lock_guard lock(pendingStoresMutex);
            pending.swap(pendingStores);
        }
        if (pending.empty()) return;
        const std::unique_lock lock(libraryMutex);
        for (const auto& [name, pso] : pending) {
            (void)StoreLocked(name.c_str(), pso.Get());
        }
    }
    catch (...) {
    }

    HRESULT Save(bool force, bool forceRewrite = false)
    {
        if (FAILED(status)) {
            return status;
        }
        const std::lock_guard saveLock(saveMutex);
        DrainPendingStores();
        const auto now = Clock::now();
        if (!force && !forceRewrite && lastSaveAttempt != Clock::time_point::min() &&
            now - lastSaveAttempt < kSaveInterval) {
            return S_FALSE;
        }
        const HRESULT csHr = warmCompute.Save();
        (void)slowCompute.Save();
        const HRESULT warmHr = FAILED(csHr) ? csHr : (csHr == S_OK ? S_OK : S_FALSE);

        TemporaryFile temp;
        PipelineCacheHeader saved = header;
        uint64_t writtenGeneration = 0;
        std::error_code dirError;
        std::filesystem::create_directories(path.parent_path(), dirError);
        if (dirError) {
            return HRESULT_FROM_WIN32(dirError.value());
        }
        SIZE_T initialBytes = 0u;
        {
            const std::shared_lock libraryLock(libraryMutex);
            if (!forceRewrite && generation == savedGeneration) {
                if (warmHr == S_OK) {
                    lastSaveAttempt = now;
                }
                return warmHr;
            }
            lastSaveAttempt = now;
            initialBytes = library->GetSerializedSize();
        }
        if (!initialBytes || initialBytes > (std::numeric_limits<size_t>::max)() - sizeof(saved) ||
            initialBytes > static_cast<uint64_t>((std::numeric_limits<LONGLONG>::max)()) - sizeof(saved)) {
            return E_FAIL;
        }
        {
            static std::atomic<uint64_t> tempSequence{0};
            temp.path = path;
            temp.path += L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
                std::to_wstring(GetTickCount64()) + L"." +
                std::to_wstring(tempSequence.fetch_add(1, std::memory_order_relaxed)) + L".tmp";
            MappedFile output;
            output.file.value = CreateFileW(temp.path.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (output.file.value == INVALID_HANDLE_VALUE) {
                return LastErrorHr();
            }
            temp.ownsFile = true;

            auto remapOutput = [&](SIZE_T payloadBytes) -> HRESULT {
                if (output.data) {
                    UnmapViewOfFile(output.data);
                    output.data = nullptr;
                }
                if (output.mapping.value && output.mapping.value != INVALID_HANDLE_VALUE) {
                    CloseHandle(output.mapping.value);
                    output.mapping.value = nullptr;
                }
                if (!payloadBytes || payloadBytes > (std::numeric_limits<size_t>::max)() - sizeof(saved) ||
                    payloadBytes > static_cast<uint64_t>((std::numeric_limits<LONGLONG>::max)()) - sizeof(saved)) {
                    return E_FAIL;
                }
                output.size = sizeof(saved) + payloadBytes;
                LARGE_INTEGER length{};
                length.QuadPart = static_cast<LONGLONG>(output.size);
                if (!SetFilePointerEx(output.file.value, length, nullptr, FILE_BEGIN) ||
                    !SetEndOfFile(output.file.value)) {
                    return LastErrorHr();
                }
                return output.Map(true);
            };

            SIZE_T allocatedBytes = initialBytes;
            HRESULT hr = remapOutput(allocatedBytes);
            if (FAILED(hr)) {
                return hr;
            }
            bool serialized = false;
            for (int attempt = 0; attempt < 3; ++attempt) {
                SIZE_T neededBytes = 0u;
                {
                    const std::shared_lock libraryLock(libraryMutex);
                    if (generation == savedGeneration) {
                        return warmHr;
                    }
                    neededBytes = library->GetSerializedSize();
                    if (neededBytes == allocatedBytes) {
                        writtenGeneration = generation;
                        hr = library->Serialize(output.data + sizeof(saved), neededBytes);
                        if (FAILED(hr)) {
                            return hr;
                        }
                        saved.payloadBytes = neededBytes;
                        serialized = true;
                        break;
                    }
                    if (attempt == 2) {
                        hr = remapOutput(neededBytes);
                        if (FAILED(hr)) {
                            return hr;
                        }
                        writtenGeneration = generation;
                        hr = library->Serialize(output.data + sizeof(saved), neededBytes);
                        if (FAILED(hr)) {
                            return hr;
                        }
                        saved.payloadBytes = neededBytes;
                        serialized = true;
                        break;
                    }
                }
                allocatedBytes = neededBytes;
                hr = remapOutput(allocatedBytes);
                if (FAILED(hr)) {
                    return hr;
                }
            }
            if (!serialized) {
                return E_FAIL;
            }
            saved.checksum = PipelineCacheChecksum(output.data + sizeof(saved), static_cast<size_t>(saved.payloadBytes));
            std::memcpy(output.data, &saved, sizeof(saved));
            if (!FlushViewOfFile(output.data, output.size) || !FlushFileBuffers(output.file.value)) {
                return LastErrorHr();
            }
        }
        const HRESULT hr = PublishSnapshot(temp.path, path);
        if (FAILED(hr)) {
            return hr;
        }
        temp.ownsFile = false;
        savedGeneration = writtenGeneration;
        blobBytes.store(saved.payloadBytes, std::memory_order_relaxed);
        saveCount.fetch_add(1, std::memory_order_relaxed);
        return S_OK;
    }
};

TranslatedPipelineLibrary::TranslatedPipelineLibrary(
    ID3D12Device* device,
    const std::filesystem::path& cacheDirectory,
    uint64_t driverVersion,
    uint32_t flags,
    bool openExisting)
    : impl_(std::make_unique<Impl>())
{
    impl_->Open(device, cacheDirectory, driverVersion, flags, openExisting);
}

TranslatedPipelineLibrary::~TranslatedPipelineLibrary()
{
    SaveIfDirty(true);
}

HRESULT TranslatedPipelineLibrary::Status() const noexcept
{
    return impl_->status;
}

const std::filesystem::path& TranslatedPipelineLibrary::Path() const noexcept
{
    return impl_->path;
}

bool TranslatedPipelineLibrary::StaticSamplerDiskCacheAllowed() const noexcept
{
    return impl_->staticSamplerDiskCacheAllowed;
}

bool TranslatedPipelineLibrary::IsWarmLibrary() const noexcept
{
    return impl_->warmOnDisk;
}

bool TranslatedPipelineLibrary::IsWarmCacheServing() const noexcept
{
    return impl_->IsWarmServing();
}

uint32_t TranslatedPipelineLibrary::LibraryShardCount() const noexcept
{
    return static_cast<uint32_t>(1u + impl_->readOnlyShards.size());
}

bool TranslatedPipelineLibrary::CanUseDeterministicStaticSamplerKey(
    bool hasStaticSamplers, bool allStaticSamplersPrimed) const noexcept
{
    if (!hasStaticSamplers) {
        return true;
    }
    return impl_->staticSamplerDiskCacheAllowed && allStaticSamplersPrimed;
}

PipelineLibraryTelemetry TranslatedPipelineLibrary::Telemetry() const noexcept
{
    PipelineLibraryTelemetry t{};
    t.loadedCount = impl_->loadedCount.load(std::memory_order_relaxed);
    t.storedCount = impl_->storedCount.load(std::memory_order_relaxed);
    t.compileMissCount = impl_->compileMissCount.load(std::memory_order_relaxed);
    t.saveCount = impl_->saveCount.load(std::memory_order_relaxed);
    t.blobBytes = impl_->blobBytes.load(std::memory_order_relaxed);
    t.totalLoadUs = impl_->totalLoadUs.load(std::memory_order_relaxed);
    t.totalCompileUs = impl_->totalCompileUs.load(std::memory_order_relaxed);
    t.lazyRegisteredCount = impl_->lazyRegisteredCount.load(std::memory_order_relaxed);
    t.lazyMaterializedCount = impl_->lazyMaterializedCount.load(std::memory_order_relaxed);
    t.lazyCacheHitCount = impl_->lazyCacheHitCount.load(std::memory_order_relaxed);
    t.lazyDedupHitCount = impl_->lazyDedupHitCount.load(std::memory_order_relaxed);
    t.activeDedupEntries = impl_->activeDedupEntries.load(std::memory_order_relaxed);
    t.inFlightCoalescedCount = impl_->inFlightCoalescedCount.load(std::memory_order_relaxed);
    t.prewarmSubmittedCount = impl_->prewarmSubmittedCount.load(std::memory_order_relaxed);
    t.prewarmCompletedCount = impl_->prewarmCompletedCount.load(std::memory_order_relaxed);
    t.warmOnDisk = impl_->warmOnDisk;
    t.warmCacheServing = impl_->IsWarmServing();
    t.libraryShardCount = static_cast<uint32_t>(1u + impl_->readOnlyShards.size());
    t.queueWait = impl_->queueWaitTiming.Snapshot();
    t.prepare = impl_->prepareTiming.Snapshot();
    t.cacheLoad = impl_->cacheLoadTiming.Snapshot();
    t.coldCompile = impl_->coldCompileTiming.Snapshot();
    t.memoryThrottle = impl_->memoryThrottleTiming.Snapshot();
    return t;
}

uint64_t TranslatedPipelineLibrary::FingerprintComputeDesc(
    const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc) noexcept
{
    uint64_t h = 14695981039346656037ull;
    const uint8_t tag = 'C';
    h = HashBytes64(h, &tag, sizeof(tag));
    h = HashBytes64(h, &desc.pRootSignature, sizeof(desc.pRootSignature));
    h = HashBytes64(h, &desc.NodeMask, sizeof(desc.NodeMask));
    h = HashBytes64(h, &desc.Flags, sizeof(desc.Flags));
    h = HashBytecode64(h, desc.CS);
    return FinalizeFingerprint(h);
}

uint64_t TranslatedPipelineLibrary::FingerprintGraphicsDesc(
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    uint64_t h = 14695981039346656037ull;
    const uint8_t tag = 'G';
    h = HashBytes64(h, &tag, sizeof(tag));
    h = HashBytes64(h, &desc.pRootSignature, sizeof(desc.pRootSignature));
    h = HashBytecode64(h, desc.VS);
    h = HashBytecode64(h, desc.PS);
    h = HashBytecode64(h, desc.DS);
    h = HashBytecode64(h, desc.HS);
    h = HashBytecode64(h, desc.GS);
    const uint64_t fixedHash = detail::HashGraphicsFixedState(desc, false);
    h = HashBytes64(h, &fixedHash, sizeof(fixedHash));
    return FinalizeFingerprint(h);
}

uint64_t TranslatedPipelineLibrary::FingerprintStreamDesc(
    const D3D12_PIPELINE_STATE_STREAM_DESC& desc) noexcept
{
    uint64_t h = 14695981039346656037ull;
    const uint8_t tag = 'S';
    h = HashBytes64(h, &tag, sizeof(tag));
    h = HashBytes64(h, &desc.SizeInBytes, sizeof(desc.SizeInBytes));
    if (!desc.pPipelineStateSubobjectStream || desc.SizeInBytes == 0u) {
        return FinalizeFingerprint(h);
    }
    const auto* base = static_cast<const std::byte*>(desc.pPipelineStateSubobjectStream);
    size_t offset = 0u;
    while (offset + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= desc.SizeInBytes) {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type{};
        std::memcpy(&type, base + offset, sizeof(type));
        h = HashBytes64(h, &type, sizeof(type));
        bool ok = false;
        switch (type) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
            ok = AdvanceStreamSubobject<ID3D12RootSignature*>(base, desc.SizeInBytes, offset, h);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
            ok = AdvanceStreamSubobject<D3D12_SHADER_BYTECODE>(base, desc.SizeInBytes, offset, h);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
            ok = AdvanceStreamSubobject<D3D12_BLEND_DESC>(base, desc.SizeInBytes, offset, h);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
            ok = AdvanceStreamSubobject<UINT>(base, desc.SizeInBytes, offset, h);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:
            ok = AdvanceStreamSubobject<D3D12_RASTERIZER_DESC>(base, desc.SizeInBytes, offset, h);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
            ok = AdvanceStreamSubobject<D3D12_DEPTH_STENCIL_DESC>(base, desc.SizeInBytes, offset, h);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:
            ok = AdvanceStreamSubobject<D3D12_DEPTH_STENCIL_DESC1>(base, desc.SizeInBytes, offset, h);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2:
            ok = AdvanceStreamSubobject<D3D12_DEPTH_STENCIL_DESC2>(base, desc.SizeInBytes, offset, h);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
            ok = AdvanceStreamSubobject<D3D12_INPUT_LAYOUT_DESC>(base, desc.SizeInBytes, offset, h);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
            ok = AdvanceStreamSubobject<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>(base, desc.SizeInBytes, offset, h);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
            ok = AdvanceStreamSubobject<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(base, desc.SizeInBytes, offset, h);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
            ok = AdvanceStreamSubobject<D3D12_RT_FORMAT_ARRAY>(base, desc.SizeInBytes, offset, h);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
            ok = AdvanceStreamSubobject<DXGI_FORMAT>(base, desc.SizeInBytes, offset, h);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
            ok = AdvanceStreamSubobject<DXGI_SAMPLE_DESC>(base, desc.SizeInBytes, offset, h);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
            ok = AdvanceStreamSubobject<UINT>(base, desc.SizeInBytes, offset, h);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:
            ok = AdvanceStreamSubobject<D3D12_PIPELINE_STATE_FLAGS>(base, desc.SizeInBytes, offset, h);
            break;
        default:
            break;
        }
        if (!ok) {
            h = HashBytes64(h, base + offset, desc.SizeInBytes - offset);
            break;
        }
    }
    return FinalizeFingerprint(h);
}

HRESULT TranslatedPipelineLibrary::TryLoadCompute(const wchar_t* name,
    const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc, REFIID iid, void** out,
    bool* outFromDedup) noexcept
try
{
    const uint64_t fp = FingerprintComputeDesc(desc);
    return impl_->TryLoad(name, fp, iid, out, [&](ID3D12PipelineLibrary1* library) {
        return library->LoadComputePipeline(name, &desc, iid, out);
    }, outFromDedup);
}
catch (...) {
    return E_FAIL;
}

HRESULT TranslatedPipelineLibrary::TryLoadGraphics(const wchar_t* name,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, REFIID iid, void** out,
    bool* outFromDedup) noexcept
try
{
    const uint64_t fp = FingerprintGraphicsDesc(desc);
    return impl_->TryLoad(name, fp, iid, out, [&](ID3D12PipelineLibrary1* library) {
        return library->LoadGraphicsPipeline(name, &desc, iid, out);
    }, outFromDedup);
}
catch (...) {
    return E_FAIL;
}

HRESULT TranslatedPipelineLibrary::TryLoadPipeline(const wchar_t* name,
    const D3D12_PIPELINE_STATE_STREAM_DESC& desc, REFIID iid, void** out,
    bool* outFromDedup) noexcept
try
{
    const uint64_t fp = FingerprintStreamDesc(desc);
    return impl_->TryLoad(name, fp, iid, out, [&](ID3D12PipelineLibrary1* library) {
        return library->LoadPipeline(name, &desc, iid, out);
    }, outFromDedup);
}
catch (...) {
    return E_FAIL;
}

HRESULT TranslatedPipelineLibrary::StorePipeline(const wchar_t* name, ID3D12PipelineState* pso) noexcept
try
{
    return StorePipelineWithFingerprint(name, pso, 0ull);
}
catch (...) {
    return E_FAIL;
}

HRESULT TranslatedPipelineLibrary::StorePipelineWithFingerprint(
    const wchar_t* name, ID3D12PipelineState* pso, uint64_t descFingerprint) noexcept
try
{
    if (!name || !name[0] || !pso) {
        return E_INVALIDARG;
    }
    if (descFingerprint != 0ull) {
        impl_->RememberDedupPso(name, pso, descFingerprint);
    }
    if (!CanUseDiskLibraryForPsoCacheKey(std::wstring_view(name), impl_->staticSamplerDiskCacheAllowed)) {
        return S_FALSE;
    }
    if (FAILED(impl_->status)) {
        return impl_->status;
    }
    const std::unique_lock lock(impl_->libraryMutex, std::try_to_lock);
    if (lock.owns_lock()) {
        return impl_->StoreLocked(name, pso);
    }
    {
        const std::lock_guard pendingLock(impl_->pendingStoresMutex);
        impl_->pendingStores.try_emplace(std::wstring(name), pso);
    }
    return S_FALSE;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT TranslatedPipelineLibrary::SaveIfDirty(bool force, bool forceRewrite) noexcept
try
{
    return impl_->Save(force, forceRewrite);
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

void TranslatedPipelineLibrary::RecordCompileMiss(uint64_t elapsedUs) noexcept
{
    impl_->compileMissCount.fetch_add(1, std::memory_order_relaxed);
    impl_->totalCompileUs.fetch_add(elapsedUs, std::memory_order_relaxed);
    impl_->coldCompileTiming.Record(elapsedUs);
}

void TranslatedPipelineLibrary::RecordInFlightCoalesced() noexcept
{
    impl_->inFlightCoalescedCount.fetch_add(1, std::memory_order_relaxed);
}

void TranslatedPipelineLibrary::NoteLazyRegistered() noexcept
{
    impl_->lazyRegisteredCount.fetch_add(1, std::memory_order_relaxed);
}

void TranslatedPipelineLibrary::NoteLazyMaterialized(bool cacheHit, bool dedupHit) noexcept
{
    impl_->lazyMaterializedCount.fetch_add(1, std::memory_order_relaxed);
    if (cacheHit) {
        impl_->lazyCacheHitCount.fetch_add(1, std::memory_order_relaxed);
    }
    if (dedupHit) {
        impl_->lazyDedupHitCount.fetch_add(1, std::memory_order_relaxed);
    }
}

void TranslatedPipelineLibrary::NotePrewarmSubmitted() noexcept
{
    impl_->prewarmSubmittedCount.fetch_add(1, std::memory_order_relaxed);
}

void TranslatedPipelineLibrary::NotePrewarmCompleted() noexcept
{
    impl_->prewarmCompletedCount.fetch_add(1, std::memory_order_relaxed);
}

void TranslatedPipelineLibrary::RecordQueueWaitUs(uint64_t elapsedUs) noexcept
{
    impl_->queueWaitTiming.Record(elapsedUs);
}

void TranslatedPipelineLibrary::RecordPrepareUs(uint64_t elapsedUs) noexcept
{
    impl_->prepareTiming.Record(elapsedUs);
}

void TranslatedPipelineLibrary::RecordColdCompileUs(uint64_t elapsedUs) noexcept
{
    impl_->coldCompileTiming.Record(elapsedUs);
}

void TranslatedPipelineLibrary::RecordMemoryThrottleUs(uint64_t elapsedUs) noexcept
{
    impl_->memoryThrottleTiming.Record(elapsedUs);
}

bool TranslatedPipelineLibrary::IsWarmCompute(const std::array<uint8_t, 32>& sha) const noexcept
try { return impl_->warmCompute.Contains(ComputeUsageKey(sha)); }
catch (...) { return false; }

std::vector<std::array<uint8_t, 32>> TranslatedPipelineLibrary::SnapshotWarmComputeShas() const
{
    std::vector<std::array<uint8_t, 32>> out;
    out.reserve(impl_->warmCompute.loaded.size());
    for (const auto& hex : impl_->warmCompute.loaded) {
        std::array<uint8_t, 32> sha{};
        if (ParseHexSha256(hex, sha)) {
            out.push_back(sha);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

void TranslatedPipelineLibrary::NoteWarmCompute(const std::array<uint8_t, 32>& sha, bool persistNow) noexcept
try { impl_->warmCompute.Note(ComputeUsageKey(sha), persistNow); }
catch (...) {}

bool TranslatedPipelineLibrary::IsSlowCompute(const std::array<uint8_t, 32>& sha) const noexcept
try { return impl_->slowCompute.Contains(ComputeUsageKey(sha)); }
catch (...) { return false; }

void TranslatedPipelineLibrary::NoteSlowCompute(const std::array<uint8_t, 32>& sha) noexcept
try { impl_->slowCompute.Note(ComputeUsageKey(sha)); }
catch (...) {}

void TranslatedPipelineLibrary::SaveUsageHistory() noexcept
{
    (void)impl_->warmCompute.Save();
    (void)impl_->slowCompute.Save();
}

void RegisterPrimaryPsoTelemetry(
    const std::shared_ptr<TranslatedPipelineLibrary>& library,
    const std::shared_ptr<AsyncPsoCompiler>& compiler) noexcept
{
    auto& reg = GlobalPrimaryTelemetryRegistry();
    const std::lock_guard lock(reg.mutex);
    reg.library = library;
    reg.compiler = compiler;
}

bool SnapshotPrimaryPsoTelemetry(
    PipelineLibraryTelemetry& outLib,
    PsoWorkerPoolTelemetry& outPool) noexcept
{
    outLib = {};
    outPool = {};
    std::shared_ptr<TranslatedPipelineLibrary> lib;
    std::shared_ptr<AsyncPsoCompiler> comp;
    {
        auto& reg = GlobalPrimaryTelemetryRegistry();
        const std::lock_guard lock(reg.mutex);
        lib = reg.library.lock();
        comp = reg.compiler.lock();
    }
    if (!lib && !comp) {
        return false;
    }
    if (lib) {
        outLib = lib->Telemetry();
    }
    if (comp) {
        outPool = comp->WorkerPoolTelemetry();
    }
    return true;
}

uint32_t ConfiguredFramePsoWaitBudgetMs() noexcept
{
    if (IsTestProcess()) {
        return pso_internal::ReadFramePsoWaitBudgetEnvMs();
    }
    static const uint32_t cached = pso_internal::ReadFramePsoWaitBudgetEnvMs();
    return cached;
}

uint32_t ConfiguredFrameComputePsoBudgetMs() noexcept
{
    if (IsTestProcess()) {
        return pso_internal::ReadClampedEnvMs(
            L"PC_COMPAT_D3D12_COMPUTE_PSO_BUDGET_MS", pso_internal::kDefaultFrameComputePsoBudgetMs);
    }
    static const uint32_t cached = pso_internal::ReadClampedEnvMs(
        L"PC_COMPAT_D3D12_COMPUTE_PSO_BUDGET_MS", pso_internal::kDefaultFrameComputePsoBudgetMs);
    return cached;
}

bool PrewarmComputePsoEnabled() noexcept
{
    if (IsTestProcess()) {
        return pso_internal::ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PREWARM_COMPUTE");
    }
    static const bool cached =
        pso_internal::ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PREWARM_COMPUTE");
    return cached;
}

void NotifyPresentFrameEnd() noexcept
{
    const std::lock_guard lock(pso_internal::g_budgetWindowMutex);
    const auto now = Clock::now();
    pso_internal::g_normalGraphicsBudget.spentUs = 0ull;
    pso_internal::g_normalGraphicsBudget.lastMark = now;
    pso_internal::g_screenPassBudget.spentUs = 0ull;
    pso_internal::g_screenPassBudget.lastMark = now;
    pso_internal::g_computeCompileBudget.spentUs = 0ull;
    pso_internal::g_computeCompileBudget.lastMark = now;
    pso_internal::g_fallbackWindowSpentUs = 0ull;
    pso_internal::g_fallbackLastMark = now;
    pso_internal::g_fallbackWindowActive = false;
    pso_internal::g_fallbackRefreshesSincePresent = 0u;
    pso_internal::g_framePsoWaitLastResetMs = GetTickCount64();
    pso_internal::g_hasPresentMark = true;
    pso_internal::g_lastPresentTime = now;
}

void ResetFramePsoWaitBudget() noexcept
{
    NotifyPresentFrameEnd();
}

uint64_t RemainingFramePsoWaitBudgetUs(bool screenPassPriority) noexcept
{
    return pso_internal::RemainingBucketBudgetUs(
        screenPassPriority ? pso_internal::PsoBudgetBucket::ScreenPassGraphics
                           : pso_internal::PsoBudgetBucket::NormalGraphics);
}

void ConsumeFramePsoWaitBudgetUs(uint64_t elapsedUs, bool screenPassPriority) noexcept
{
    pso_internal::ConsumeBucketBudgetDirectUs(
        screenPassPriority ? pso_internal::PsoBudgetBucket::ScreenPassGraphics
                           : pso_internal::PsoBudgetBucket::NormalGraphics,
        elapsedUs);
}

GraphicsPsoWaitSlice::GraphicsPsoWaitSlice(bool screenPassPriority, uint64_t maxUs) noexcept
    : screenPassPriority_(screenPassPriority),
      grantedUs_(pso_internal::BeginBucketWaitSlice(
          screenPassPriority ? pso_internal::PsoBudgetBucket::ScreenPassGraphics
                             : pso_internal::PsoBudgetBucket::NormalGraphics,
          maxUs))
{
}

GraphicsPsoWaitSlice::~GraphicsPsoWaitSlice()
{
    if (grantedUs_ != 0ull) {
        pso_internal::EndBucketWaitSlice(
            screenPassPriority_ ? pso_internal::PsoBudgetBucket::ScreenPassGraphics
                                : pso_internal::PsoBudgetBucket::NormalGraphics);
    }
}

} // namespace pc_compat::translated_shader_cache
