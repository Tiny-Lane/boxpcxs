#include "translated_pipeline_library.h"

#include <dxgi1_4.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <limits>
#include <list>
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
namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
constexpr auto kSaveInterval = std::chrono::seconds(20);
constexpr uint32_t kMagic = 0x4c504350u; // PCPL on Windows.
constexpr uint32_t kVersion = 3; // v3: DATA_VOLATILE root descriptors + bounded VS root SRVs/UAVs.
// Matches the reference layer's per-frame pipeline wait budget (500 ms): a
// world's first frame asks for over a thousand new pipelines, and a lower
// budget drops the ones still compiling (Victory pipeline/make.rs wait_budget).
constexpr uint32_t kDefaultFramePsoWaitBudgetMs = 500u;
constexpr uint32_t kScreenPassPsoWaitBudgetMs = 2500u;
constexpr uint32_t kDefaultFrameComputePsoBudgetMs = 500u;
constexpr uint32_t kMaxFramePsoWaitBudgetMs = 30000u;
constexpr ULONGLONG kFallbackBudgetWindowMs = 8000ull;
constexpr uint32_t kFallbackWindowMaxGrantMs = 4000u;
constexpr uint32_t kMaxFallbackRefreshesWithoutPresent = 2u;
constexpr size_t kMaxWarmGfxPairs = 8192u;
constexpr size_t kMaxWarmGfxFileBytes = 2u * 1024u * 1024u;
constexpr uint32_t kLargePrewarmRecordBytes = 128u * 1024u;
constexpr uint32_t kVendorIdNvidia = 0x10DEu;
constexpr std::wstring_view kStaticSamplerKeySuffix = L"_ss";

enum class PsoBudgetBucket : uint8_t {
    NormalGraphics = 0u,
    ScreenPassGraphics = 1u,
    ComputeCompile = 2u,
};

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

bool IsTestProcess() noexcept
{
    static const bool isTest = []() noexcept {
        wchar_t path[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (len < 9u || len >= MAX_PATH) {
            return false;
        }
        return _wcsicmp(path + (len - 9u), L"_test.exe") == 0;
    }();
    return isTest;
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

bool BvhRuntimeEnabled() noexcept
{
    const auto readEnv = []() noexcept {
        wchar_t buf[16]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_BVH_ENABLED", buf, static_cast<DWORD>(std::size(buf)));
        return len == 1u && buf[0] == L'1';
    };
    if (IsTestProcess()) {
        return readEnv();
    }
    static const bool enabled = readEnv();
    return enabled;
}

// Resolves adapter PCI VendorId without adding a static dxgi.lib import.
uint32_t QueryAdapterVendorId(const LUID& luid) noexcept
{
    using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
    HMODULE dxgiMod = GetModuleHandleW(L"dxgi.dll");
    bool loadedHere = false;
    if (!dxgiMod) {
        dxgiMod = LoadLibraryW(L"dxgi.dll");
        loadedHere = (dxgiMod != nullptr);
    }
    if (!dxgiMod) {
        return 0u;
    }
    uint32_t vendorId = 0u;
    {
        const auto createFactory = reinterpret_cast<CreateFactoryFn>(
            GetProcAddress(dxgiMod, "CreateDXGIFactory1"));
        if (createFactory) {
            ComPtr<IDXGIFactory4> factory;
            if (SUCCEEDED(createFactory(IID_PPV_ARGS(factory.GetAddressOf()))) && factory) {
                ComPtr<IDXGIAdapter1> adapter;
                if (SUCCEEDED(factory->EnumAdapterByLuid(
                        luid, IID_PPV_ARGS(adapter.GetAddressOf()))) &&
                    adapter) {
                    DXGI_ADAPTER_DESC1 desc{};
                    if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                        vendorId = desc.VendorId;
                    }
                }
            }
        }
    }
    if (loadedHere) {
        FreeLibrary(dxgiMod);
    }
    return vendorId;
}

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

std::wstring BuildComputeCacheKeyFromEntry(const PackIndexEntry& entry)
{
    wchar_t keyBuf[96]{};
    detail::FormatPsoCacheKeyName(
        keyBuf, L'C', entry.sourceSha256, nullptr, static_cast<uint64_t>(entry.featureMask));
    std::wstring cacheKey(keyBuf);
    if ((entry.featureMask & kFeatStaticSamplers) != 0u) {
        cacheKey += kStaticSamplerKeySuffix;
    }
    return cacheKey;
}

bool IsStaticSamplerPipelineKey(std::wstring_view key) noexcept
{
    return key.size() > kStaticSamplerKeySuffix.size() &&
           key.ends_with(kStaticSamplerKeySuffix);
}

bool IsLowerHexDigit(wchar_t ch) noexcept
{
    return (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f');
}

// Detects process-local "_r<16-hex>" pointer tags appended when static-sampler
// disk caching is disabled. Process-scoped keys must never touch disk .psolib.
bool HasProcessScopedRootTag(std::wstring_view key) noexcept
{
    if (IsStaticSamplerPipelineKey(key)) {
        key.remove_suffix(kStaticSamplerKeySuffix.size());
    }
    if (key.size() < 18u) {
        return false;
    }
    const size_t start = key.size() - 18u;
    if (key[start] != L'_' || key[start + 1u] != L'r') {
        return false;
    }
    for (size_t i = 0u; i < 16u; ++i) {
        if (!IsLowerHexDigit(key[start + 2u + i])) {
            return false;
        }
    }
    return true;
}

// On NVIDIA D3D12 (VendorId 0x10DE), static samplers live in a driver-owned
// per-process table whose indices are baked into serialized ID3D12PipelineLibrary1
// blobs. Cross-process .psolib reuse on NVIDIA binds wrong static samplers whenever
// root signature creation order differs. Fail closed for NVIDIA and unknown vendors,
// while permitting deterministic '_ss' disk caching on verified non-NVIDIA adapters
// (AMD, Intel, WARP) unless opted out with PC_COMPAT_D3D12_PSOLIB_STATIC_SAMPLERS=0.
bool IsStaticSamplerDiskCacheAllowedForVendor(uint32_t vendorId) noexcept
{
    if (vendorId == 0u || vendorId == kVendorIdNvidia) {
        return false;
    }
    const auto readEnv = []() noexcept {
        return ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PSOLIB_STATIC_SAMPLERS");
    };
    if (IsTestProcess()) {
        return readEnv();
    }
    static const bool allow = readEnv();
    return allow;
}

bool CanUseDiskLibraryForKey(std::wstring_view key, bool allowStaticSamplerDiskCache) noexcept
{
    if (HasProcessScopedRootTag(key)) {
        return false;
    }
    if (IsStaticSamplerPipelineKey(key) && !allowStaticSamplerDiskCache) {
        return false;
    }
    return true;
}

void AppendStaticSamplerRootScopedSuffix(
    std::wstring& key, const ID3D12RootSignature* root, bool allowStaticSamplerDiskCache)
{
    if (root && !allowStaticSamplerDiskCache) {
        static constexpr wchar_t kHex[] = L"0123456789abcdef";
        const uintptr_t addr = reinterpret_cast<uintptr_t>(root);
        wchar_t tag[18]{L'_', L'r'};
        for (int i = 0; i < 16; ++i) {
            tag[2 + i] = kHex[(addr >> ((15 - i) * 4)) & 0xFu];
        }
        key.append(tag, 18u);
    }
    key.append(kStaticSamplerKeySuffix);
}

struct ActiveCompileOutcome {
    bool resolvedFromCache = false;
    const TranslatedPipelineLibrary* storedLibrary = nullptr;
};

thread_local ActiveCompileOutcome* g_activeCompileOutcome = nullptr;
thread_local bool g_backgroundSubmitLargeDeferred = false;
thread_local bool g_submitHeavyCompute = false;

struct HeavyComputeSubmitScope {
    bool prev = false;
    explicit HeavyComputeSubmitScope(bool enable) noexcept : prev(g_submitHeavyCompute)
    {
        g_submitHeavyCompute = enable;
    }
    ~HeavyComputeSubmitScope() { g_submitHeavyCompute = prev; }
};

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
    return remUs;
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

struct ScopedBucketWaitSlice {
    PsoBudgetBucket bucket = PsoBudgetBucket::NormalGraphics;
    uint64_t grantedUs = 0ull;

    ScopedBucketWaitSlice(PsoBudgetBucket b, uint64_t maxWantUs) noexcept
        : bucket(b), grantedUs(BeginBucketWaitSlice(b, maxWantUs))
    {
    }

    ~ScopedBucketWaitSlice()
    {
        if (grantedUs > 0ull) {
            EndBucketWaitSlice(bucket);
        }
    }

    ScopedBucketWaitSlice(const ScopedBucketWaitSlice&) = delete;
    ScopedBucketWaitSlice& operator=(const ScopedBucketWaitSlice&) = delete;
};

uint32_t ReadFramePsoWaitBudgetEnvMs() noexcept
{
    return ReadClampedEnvMs(L"PC_COMPAT_D3D12_PSO_WAIT_BUDGET_MS", kDefaultFramePsoWaitBudgetMs);
}

struct CacheHeader {
    uint32_t magic = kMagic;
    uint32_t version = kVersion;
    uint32_t adapterLow = 0;
    int32_t adapterHigh = 0;
    uint64_t driverVersion = 0;
    uint64_t payloadBytes = 0;
    uint64_t checksum = 0;
    uint32_t flags = 0;
    std::array<uint32_t, 5> reserved{};
};
static_assert(sizeof(CacheHeader) == 64);
static_assert(offsetof(CacheHeader, checksum) == 32);

uint64_t Checksum(const std::byte* data, size_t size) noexcept
{
    uint64_t value = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) {
        value ^= std::to_integer<uint8_t>(data[i]);
        value *= 1099511628211ull;
    }
    return value;
}

uint64_t ElapsedUs(Clock::time_point start) noexcept
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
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
        length.QuadPart <= static_cast<LONGLONG>(sizeof(CacheHeader)) ||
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

constexpr size_t kMaxActiveDedupEntries = 16384u;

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
    } else {
        hash = HashBytes64(hash, payload, sizeof(T));
    }
    offset += step;
    return true;
}

} // namespace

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
    std::filesystem::path warmGfxPath;
    CacheHeader header;
    HRESULT status = E_INVALIDARG;
    uint32_t adapterVendorId = 0u;
    bool staticSamplerDiskCacheAllowed = false;
    // The API borrows the serialized input until the library is released.
    std::unique_ptr<MappedFile> snapshot;
    ComPtr<ID3D12PipelineLibrary1> library;
    std::shared_mutex libraryMutex;
    std::array<LoadShard, 128> loadShards;
    std::unordered_set<std::wstring, PipelineNameHash, std::equal_to<>> names;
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
    std::atomic<uint64_t> warmGfxPairsLoaded{0};
    std::atomic<uint64_t> warmGfxPairsRecorded{0};
    std::unordered_set<std::string> loadedWarmGfxPairs; // Immutable after Open().
    std::mutex warmGfxMutex;
    std::unordered_set<std::string> observedWarmGfxPairs; // Protected by warmGfxMutex.
    uint64_t warmGfxGeneration = 0; // Protected by warmGfxMutex.
    uint64_t savedWarmGfxGeneration = 0; // Protected by saveMutex.

    void LoadWarmGraphicsPairs() noexcept
    try
    {
        if (warmGfxPath.empty()) {
            return;
        }
        FileHandle file;
        file.value = CreateFileW(
            warmGfxPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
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
        while (pos < content.size() && loadedWarmGfxPairs.size() < kMaxWarmGfxPairs) {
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
                    loadedWarmGfxPairs.insert(line);
                    observedWarmGfxPairs.insert(std::move(line));
                }
            }
            pos = (eol < content.size()) ? (eol + 1u) : content.size();
        }
        warmGfxPairsLoaded.store(loadedWarmGfxPairs.size(), std::memory_order_relaxed);
    }
    catch (...) {
    }

    HRESULT SaveWarmGraphicsPairsIfDirty() noexcept
    try
    {
        if (warmGfxPath.empty()) {
            return S_FALSE;
        }
        std::vector<std::string> lines;
        uint64_t writtenGen = 0;
        {
            const std::lock_guard lock(warmGfxMutex);
            if (warmGfxGeneration == savedWarmGfxGeneration) {
                return S_FALSE;
            }
            writtenGen = warmGfxGeneration;
            lines.reserve(observedWarmGfxPairs.size());
            for (const auto& entry : observedWarmGfxPairs) {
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
        std::filesystem::create_directories(warmGfxPath.parent_path(), error);
        if (error) {
            return HRESULT_FROM_WIN32(error.value());
        }
        static std::atomic<uint64_t> warmTempSeq{0};
        TemporaryFile temp;
        temp.path = warmGfxPath;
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
        const HRESULT pubHr = PublishSnapshot(temp.path, warmGfxPath);
        if (FAILED(pubHr)) {
            return pubHr;
        }
        temp.ownsFile = false;
        savedWarmGfxGeneration = writtenGen;
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    catch (...) {
        return E_FAIL;
    }

    void Open(ID3D12Device* device, const std::filesystem::path& directory,
              uint64_t driverVersion, uint32_t flags)
    {
        if (!device || directory.empty()) {
            return;
        }
        const LUID luid = device->GetAdapterLuid();
        header.adapterLow = luid.LowPart;
        header.adapterHigh = luid.HighPart;
        header.driverVersion = driverVersion;
        header.flags = flags;
        adapterVendorId = QueryAdapterVendorId(luid);
        staticSamplerDiskCacheAllowed = IsStaticSamplerDiskCacheAllowedForVendor(adapterVendorId);
        wchar_t name[64]{};
        swprintf_s(name, L"pipeline_library_%08x%08x.psolib",
            static_cast<unsigned>(luid.HighPart), static_cast<unsigned>(luid.LowPart));
        std::error_code error;
        path = std::filesystem::absolute(directory / name, error);
        if (error) {
            status = HRESULT_FROM_WIN32(error.value());
            return;
        }
        warmGfxPath = path.parent_path() / L"warm_gfx_psos.txt";
        LoadWarmGraphicsPairs();
        ComPtr<ID3D12Device1> device1;
        status = device->QueryInterface(IID_PPV_ARGS(device1.GetAddressOf()));
        if (FAILED(status)) {
            return;
        }
        snapshot = OpenSnapshot(path);
        if (snapshot) {
            CacheHeader saved{};
            std::memcpy(&saved, snapshot->data, sizeof(saved));
            const auto* payload = snapshot->data + sizeof(saved);
            const size_t bytes = snapshot->size - sizeof(saved);
            if (saved.magic == kMagic && saved.version == kVersion && saved.adapterLow == luid.LowPart &&
                saved.adapterHigh == luid.HighPart && saved.driverVersion == driverVersion &&
                saved.flags == flags && saved.payloadBytes == bytes && saved.checksum == Checksum(payload, bytes)) {
                status = device1->CreatePipelineLibrary(payload, bytes, IID_PPV_ARGS(library.GetAddressOf()));
                if (SUCCEEDED(status)) {
                    blobBytes.store(bytes, std::memory_order_relaxed);
                    return;
                }
                library.Reset();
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
        const size_t slot = PipelineNameHash{}(key) % loadShards.size();
        const auto start = Clock::now();
        auto& shard = loadShards[slot];
        const std::lock_guard nameLock(shard.mutex);
        if (descFingerprint != 0ull) {
            const auto it = shard.activePsos.find(key);
            if (it != shard.activePsos.end() && it->second.pso &&
                it->second.descFingerprint == descFingerprint) {
                const HRESULT qiHr = it->second.pso->QueryInterface(iid, out);
                if (SUCCEEDED(qiHr) && *out) {
                    loadedCount.fetch_add(1, std::memory_order_relaxed);
                    lazyDedupHitCount.fetch_add(1, std::memory_order_relaxed);
                    if (outFromDedup) {
                        *outFromDedup = true;
                    }
                    totalLoadUs.fetch_add(ElapsedUs(start), std::memory_order_relaxed);
                    return S_OK;
                }
                *out = nullptr;
            }
        }
        if (!CanUseDiskLibraryForKey(key, staticSamplerDiskCacheAllowed)) {
            totalLoadUs.fetch_add(ElapsedUs(start), std::memory_order_relaxed);
            return E_INVALIDARG;
        }
        HRESULT hr = E_INVALIDARG;
        {
            const std::shared_lock libraryLock(libraryMutex);
            // A fresh library has no entries beyond the ones this instance stored.
            hr = !snapshot && !names.contains(key) ? E_INVALIDARG : load(library.Get());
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
        totalLoadUs.fetch_add(ElapsedUs(start), std::memory_order_relaxed);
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

    void ClearDedupCache() noexcept
    {
        for (auto& shard : loadShards) {
            const std::lock_guard lock(shard.mutex);
            shard.activePsos.clear();
        }
        activeDedupEntries.store(0, std::memory_order_relaxed);
    }

    HRESULT Save(bool force)
    {
        if (FAILED(status)) {
            return status;
        }
        const std::lock_guard saveLock(saveMutex);
        const auto now = Clock::now();
        if (!force && lastSaveAttempt != Clock::time_point::min() &&
            now - lastSaveAttempt < kSaveInterval) {
            return S_FALSE;
        }
        const HRESULT warmHr = SaveWarmGraphicsPairsIfDirty();

        TemporaryFile temp;
        CacheHeader saved = header;
        uint64_t writtenGeneration = 0;
        std::error_code dirError;
        std::filesystem::create_directories(path.parent_path(), dirError);
        if (dirError) {
            return HRESULT_FROM_WIN32(dirError.value());
        }
        SIZE_T initialBytes = 0u;
        {
            const std::shared_lock libraryLock(libraryMutex);
            if (generation == savedGeneration) {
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

            // Allocate and map the file outside libraryMutex so worker StorePipeline
            // and TryLoad calls do not stall on filesystem I/O. Retry if another worker
            // appended pipelines while unlocked.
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
                        // Final attempt under shared_lock guarantees forward progress even
                        // under continuous concurrent StorePipeline traffic.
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
            saved.checksum = Checksum(output.data + sizeof(saved), static_cast<size_t>(saved.payloadBytes));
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

TranslatedPipelineLibrary::TranslatedPipelineLibrary(ID3D12Device* device,
    const std::filesystem::path& cacheDirectory, uint64_t driverVersion, uint32_t flags)
    : impl_(std::make_unique<Impl>())
{
    impl_->Open(device, cacheDirectory, driverVersion, flags);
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

uint32_t TranslatedPipelineLibrary::AdapterVendorId() const noexcept
{
    return impl_->adapterVendorId;
}

bool TranslatedPipelineLibrary::StaticSamplerDiskCacheAllowed() const noexcept
{
    return impl_->staticSamplerDiskCacheAllowed;
}

PipelineLibraryTelemetry TranslatedPipelineLibrary::Telemetry() const noexcept
{
    return {impl_->loadedCount.load(std::memory_order_relaxed),
            impl_->storedCount.load(std::memory_order_relaxed),
            impl_->compileMissCount.load(std::memory_order_relaxed),
            impl_->saveCount.load(std::memory_order_relaxed),
            impl_->blobBytes.load(std::memory_order_relaxed),
            impl_->totalLoadUs.load(std::memory_order_relaxed),
            impl_->totalCompileUs.load(std::memory_order_relaxed),
            impl_->lazyRegisteredCount.load(std::memory_order_relaxed),
            impl_->lazyMaterializedCount.load(std::memory_order_relaxed),
            impl_->lazyCacheHitCount.load(std::memory_order_relaxed),
            impl_->lazyDedupHitCount.load(std::memory_order_relaxed),
            impl_->activeDedupEntries.load(std::memory_order_relaxed),
            impl_->inFlightCoalescedCount.load(std::memory_order_relaxed),
            impl_->prewarmSubmittedCount.load(std::memory_order_relaxed),
            impl_->prewarmCompletedCount.load(std::memory_order_relaxed),
            impl_->warmGfxPairsLoaded.load(std::memory_order_relaxed),
            impl_->warmGfxPairsRecorded.load(std::memory_order_relaxed)};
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
    if (!CanUseDiskLibraryForKey(std::wstring_view(name), impl_->staticSamplerDiskCacheAllowed)) {
        return S_FALSE;
    }
    if (FAILED(impl_->status)) {
        return impl_->status;
    }
    {
        const std::shared_lock readLock(impl_->libraryMutex);
        if (impl_->names.contains(std::wstring_view(name))) {
            return S_FALSE;
        }
    }
    const std::unique_lock lock(impl_->libraryMutex);
    const auto [entry, inserted] = impl_->names.emplace(name);
    if (!inserted) {
        return S_FALSE;
    }
    const HRESULT hr = impl_->library->StorePipeline(name, pso);
    if (SUCCEEDED(hr)) {
        ++impl_->generation;
        impl_->storedCount.fetch_add(1, std::memory_order_relaxed);
    } else if (hr == DXGI_ERROR_ALREADY_EXISTS || hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)) {
        return S_FALSE;
    } else {
        impl_->names.erase(entry);
        if (hr == E_INVALIDARG) {
            return S_FALSE;
        }
    }
    return hr;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT TranslatedPipelineLibrary::SaveIfDirty(bool force) noexcept
try
{
    return impl_->Save(force);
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

void TranslatedPipelineLibrary::ClearActiveDedupCache() noexcept
{
    impl_->ClearDedupCache();
}

void TranslatedPipelineLibrary::NotePrewarmSubmitted() noexcept
{
    impl_->prewarmSubmittedCount.fetch_add(1, std::memory_order_relaxed);
}

void TranslatedPipelineLibrary::NotePrewarmCompleted() noexcept
{
    impl_->prewarmCompletedCount.fetch_add(1, std::memory_order_relaxed);
}

std::string TranslatedPipelineLibrary::FormatWarmGraphicsPairKey(
    const std::array<uint8_t, 32>& primarySha256,
    const std::array<uint8_t, 32>* psSha256,
    bool isMesh) noexcept
try
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(psSha256 ? 131u : 71u);
    out.push_back(isMesh ? 'M' : 'G');
    out.push_back(':');
    for (const uint8_t b : primarySha256) {
        out.push_back(kHex[b >> 4u]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    out.push_back(':');
    if (psSha256) {
        for (const uint8_t b : *psSha256) {
            out.push_back(kHex[b >> 4u]);
            out.push_back(kHex[b & 0x0Fu]);
        }
    } else {
        out.append("none");
    }
    return out;
}
catch (...) {
    return {};
}

void TranslatedPipelineLibrary::NoteWarmGraphicsPair(
    const std::array<uint8_t, 32>& primarySha256,
    const std::array<uint8_t, 32>* psSha256,
    bool isMesh) noexcept
try
{
    std::string key = FormatWarmGraphicsPairKey(primarySha256, psSha256, isMesh);
    if (key.empty() || impl_->loadedWarmGfxPairs.contains(key)) {
        return;
    }
    const std::lock_guard lock(impl_->warmGfxMutex);
    if (impl_->observedWarmGfxPairs.size() >= kMaxWarmGfxPairs) {
        return;
    }
    if (impl_->observedWarmGfxPairs.emplace(std::move(key)).second) {
        ++impl_->warmGfxGeneration;
        impl_->warmGfxPairsRecorded.fetch_add(1, std::memory_order_relaxed);
    }
}
catch (...) {
}

uint32_t ConfiguredFramePsoWaitBudgetMs() noexcept
{
    if (IsTestProcess()) {
        return ReadFramePsoWaitBudgetEnvMs();
    }
    static const uint32_t cached = ReadFramePsoWaitBudgetEnvMs();
    return cached;
}

uint32_t ConfiguredFrameComputePsoBudgetMs() noexcept
{
    if (IsTestProcess()) {
        return ReadClampedEnvMs(
            L"PC_COMPAT_D3D12_COMPUTE_PSO_BUDGET_MS", kDefaultFrameComputePsoBudgetMs);
    }
    static const uint32_t cached = ReadClampedEnvMs(
        L"PC_COMPAT_D3D12_COMPUTE_PSO_BUDGET_MS", kDefaultFrameComputePsoBudgetMs);
    return cached;
}

bool PrewarmComputePsoEnabled() noexcept
{
    if (IsTestProcess()) {
        return ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PREWARM_COMPUTE");
    }
    static const bool cached = ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PREWARM_COMPUTE");
    return cached;
}

void NotifyPresentFrameEnd() noexcept
{
    const std::lock_guard lock(g_budgetWindowMutex);
    const auto now = Clock::now();
    g_normalGraphicsBudget.spentUs = 0ull;
    g_normalGraphicsBudget.lastMark = now;
    g_screenPassBudget.spentUs = 0ull;
    g_screenPassBudget.lastMark = now;
    g_computeCompileBudget.spentUs = 0ull;
    g_computeCompileBudget.lastMark = now;
    g_fallbackWindowSpentUs = 0ull;
    g_fallbackLastMark = now;
    g_fallbackWindowActive = false;
    g_fallbackRefreshesSincePresent = 0u;
    g_framePsoWaitLastResetMs = GetTickCount64();
}

void ResetFramePsoWaitBudget() noexcept
{
    NotifyPresentFrameEnd();
}

uint64_t RemainingFramePsoWaitBudgetUs(bool screenPassPriority) noexcept
{
    return RemainingBucketBudgetUs(
        screenPassPriority ? PsoBudgetBucket::ScreenPassGraphics : PsoBudgetBucket::NormalGraphics);
}

void ConsumeFramePsoWaitBudgetUs(uint64_t elapsedUs, bool screenPassPriority) noexcept
{
    ConsumeBucketBudgetDirectUs(
        screenPassPriority ? PsoBudgetBucket::ScreenPassGraphics : PsoBudgetBucket::NormalGraphics,
        elapsedUs);
}

uint64_t RemainingFrameComputeCompileBudgetUs() noexcept
{
    return RemainingBucketBudgetUs(PsoBudgetBucket::ComputeCompile);
}

void ConsumeFrameComputeCompileBudgetUs(uint64_t elapsedUs) noexcept
{
    ConsumeBucketBudgetDirectUs(PsoBudgetBucket::ComputeCompile, elapsedUs);
}

struct AsyncPsoCompiler::Impl {
    struct Job;
    using Queue = std::list<std::shared_ptr<Job>>;
    enum class JobQueueKind : uint8_t {
        None = 0u,
        BackgroundLargeDeferred = 1u,
        BackgroundDeferred = 2u,
        Background = 3u,
        Normal = 4u,
        NormalWait = 5u,
        High = 6u,
        HighWait = 7u,
    };

    struct Job {
        std::wstring key;
        CompileFn compile;
        std::vector<CompletionFn> completions;
        Queue::iterator position;
        JobQueueKind queueKind = JobQueueKind::None;
        uint32_t activeWaiters = 0u;
        PsoCompilePriority priority = PsoCompilePriority::Normal;
        bool heavyCompute = false;
        std::mutex doneMutex;
        std::condition_variable doneCv;
        bool finished = false;
        HRESULT resultHr = E_FAIL;
        Pipeline resultPso;
    };

    static constexpr uint64_t kStoppingBit = uint64_t{1} << 63u;
    static constexpr uint64_t kCountMask = kStoppingBit - 1ull;
    static constexpr auto kBgForegroundQuietWindow = std::chrono::milliseconds(250);
    static constexpr auto kCommitPressurePoll = std::chrono::milliseconds(250);

    std::shared_ptr<TranslatedPipelineLibrary> library;
    std::mutex mutex;
    std::condition_variable workChanged;
    std::condition_variable lifecycleChanged;
    Queue highWaitQueue;
    Queue highQueue;
    Queue normalWaitQueue;
    Queue normalQueue;
    Queue backgroundQueue;
    Queue backgroundDeferredQueue;
    Queue backgroundLargeDeferredQueue;
    size_t activeHighWorkers = 0u;
    size_t activeNormalWorkers = 0u;
    size_t activeBackgroundWorkers = 0u;
    size_t activeHeavyComputeWorkers = 0u;
    size_t maxBackgroundWorkers = 6u;
    size_t maxNonHighWorkers = 4u;
    size_t reservedNormalWorkers = 0u;
    size_t workerCapacity = 0u;
    size_t maxHeavyComputeWorkers = 1u;
    Clock::time_point lastForegroundActivity = Clock::time_point::min();
    Clock::time_point nextCommitPressurePoll = Clock::time_point::min();
    bool commitPressure = false; // guarded by mutex
    std::unordered_map<std::wstring, std::shared_ptr<Job>, PipelineNameHash, std::equal_to<>> jobs;
    std::vector<std::thread> workers;
    std::thread saver;
    bool stopping = false;
    std::atomic<uint64_t> submissionState{0ull};
    std::once_flag stopOnce;
    HRESULT shutdownResult = S_FALSE;

    bool TryEnterSubmission() noexcept
    {
        uint64_t cur = submissionState.load(std::memory_order_acquire);
        for (;;) {
            if ((cur & kStoppingBit) != 0ull) {
                return false;
            }
            if (submissionState.compare_exchange_weak(
                    cur, cur + 1ull, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return true;
            }
        }
    }

    struct Submission {
        Impl& owner;

        ~Submission()
        {
            const uint64_t prev = owner.submissionState.fetch_sub(1ull, std::memory_order_acq_rel);
            if ((prev & kStoppingBit) != 0ull && (prev & kCountMask) == 1ull) {
                const std::lock_guard lock(owner.mutex);
                owner.lifecycleChanged.notify_all();
            }
        }
    };

    Impl(std::shared_ptr<TranslatedPipelineLibrary> cache, unsigned workerCount)
        : library(std::move(cache))
    {
        const unsigned hw = std::thread::hardware_concurrency();
        unsigned envWorkers = 0u;
        {
            wchar_t envBuf[16]{};
            const DWORD envLen = GetEnvironmentVariableW(
                L"PC_COMPAT_D3D12_ASYNC_PSO_WORKERS", envBuf, static_cast<DWORD>(std::size(envBuf)));
            if (envLen > 0u && envLen < std::size(envBuf)) {
                wchar_t* endPtr = nullptr;
                const unsigned long parsed = std::wcstoul(envBuf, &endPtr, 10);
                if (endPtr && *endPtr == L'\0' && parsed > 0ul) {
                    envWorkers = static_cast<unsigned>(std::clamp(parsed, 1ul, 16ul));
                }
            }
        }
        const unsigned count = workerCount ? workerCount :
            (envWorkers ? envWorkers : std::clamp(hw / 3u, 2u, 8u));
        workerCapacity = count;
        // Reserve dedicated worker capacity for high-priority screen passes so cold
        // lighting/sky/tonemap shaders never stall behind world-mesh or prewarm compiles.
        const unsigned reservedHigh = (count >= 6u) ? 2u : ((count >= 3u) ? 1u : 0u);
        maxNonHighWorkers = static_cast<size_t>(count - reservedHigh);
        // Keep fair worker capacity for Normal graphics/mesh PSOs whenever both High
        // and Normal queues have work, while preserving strict High-before-Normal on
        // single-worker pools (count == 1).
        reservedNormalWorkers = (count >= 2u)
            ? (std::min)(maxNonHighWorkers, static_cast<size_t>(count / 2u))
            : 0u;
        // Keep opportunistic background prewarming tightly bounded so it never
        // starves Normal or High foreground graphics compiles on compact pools.
        const size_t desiredBg = (count <= 4u)
            ? static_cast<size_t>(1u)
            : (std::min)(
                maxNonHighWorkers > 1u ? (maxNonHighWorkers - 1u) : static_cast<size_t>(1u),
                static_cast<size_t>(count / 4u + 1u));
        maxBackgroundWorkers = (std::min)(desiredBg, maxNonHighWorkers);
        // Cap concurrent heavy/raytracing compute compiles so multi-second DXIL compiles
        // can never saturate all workers and starve foreground Graphics/Tonemap PSOs.
        maxHeavyComputeWorkers = (count >= 6u) ? static_cast<size_t>(2u) : static_cast<size_t>(1u);
        workers.reserve(count);
        try {
            for (unsigned index = 0; index < count; ++index) {
                workers.emplace_back([this] { RunWorker(); });
            }
            if (library && SUCCEEDED(library->Status())) {
                saver = std::thread([this] { RunSaver(); });
            }
        } catch (...) {
            Shutdown();
            throw;
        }
    }

    static void Complete(const CompletionFn& callback, HRESULT hr, Pipeline pso) noexcept
    {
        if (callback) {
            try {
                callback(hr, std::move(pso));
            } catch (...) {
                // A caller callback must not terminate a compiler worker.
            }
        }
    }

    HRESULT Compile(const std::wstring& key, const CompileFn& compile, Pipeline& pso) noexcept
    {
        const auto start = Clock::now();
        HRESULT hr = E_FAIL;
        ActiveCompileOutcome outcome{};
        ActiveCompileOutcome* const prevOutcome = g_activeCompileOutcome;
        g_activeCompileOutcome = &outcome;
        struct OutcomeResetGuard {
            ActiveCompileOutcome* prev = nullptr;
            ~OutcomeResetGuard() { g_activeCompileOutcome = prev; }
        } outcomeGuard{prevOutcome};
        try {
            hr = compile(pso);
        } catch (const std::bad_alloc&) {
            hr = E_OUTOFMEMORY;
        } catch (...) {
            hr = E_FAIL;
        }
        if (SUCCEEDED(hr) && !pso) {
            hr = E_FAIL;
        }
        if (FAILED(hr)) {
            pso.Reset();
        }
        if (library && hr != E_ABORT && !outcome.resolvedFromCache) {
            library->RecordCompileMiss(ElapsedUs(start));
            if (pso && outcome.storedLibrary != library.get()) {
                library->StorePipeline(key.c_str(), pso.Get());
            }
        }
        return hr;
    }

    [[nodiscard]] bool CanStartHeavyComputeLocked(bool isForeground = false) const noexcept
    {
        if (workerCapacity <= 1u) {
            return true;
        }
        if (isForeground) {
            // Reserve headroom above the background cap when the pool can
            // grant it without giving heavy jobs more than half the workers.
            const size_t fgCap = commitPressure ? 1u : (std::min)(
                maxHeavyComputeWorkers + 1u, workerCapacity / 2u);
            return activeHeavyComputeWorkers < fgCap;
        }
        return activeHeavyComputeWorkers < maxHeavyComputeWorkers;
    }

    [[nodiscard]] static Queue::iterator FindEligibleJobLocked(Queue& queue, bool allowHeavy) noexcept
    {
        if (queue.empty()) {
            return queue.end();
        }
        if (allowHeavy) {
            return queue.begin();
        }
        for (auto it = queue.begin(); it != queue.end(); ++it) {
            if (!(*it)->heavyCompute) {
                return it;
            }
        }
        return queue.end();
    }

    [[nodiscard]] bool HasEligibleInQueueLocked(Queue& queue, bool allowHeavy) const noexcept
    {
        return FindEligibleJobLocked(queue, allowHeavy) != queue.end();
    }

    [[nodiscard]] bool HasHighWorkLocked() const noexcept
    {
        return !highWaitQueue.empty() || !highQueue.empty();
    }

    [[nodiscard]] bool HasEligibleHighWorkLocked(bool allowHeavy) noexcept
    {
        return HasEligibleInQueueLocked(highWaitQueue, allowHeavy) ||
            HasEligibleInQueueLocked(highQueue, allowHeavy);
    }

    [[nodiscard]] bool HasNormalWorkLocked() const noexcept
    {
        return !normalWaitQueue.empty() || !normalQueue.empty();
    }

    [[nodiscard]] bool HasEligibleNormalWorkLocked(bool allowHeavy) noexcept
    {
        return HasEligibleInQueueLocked(normalWaitQueue, allowHeavy) ||
            HasEligibleInQueueLocked(normalQueue, allowHeavy);
    }

    [[nodiscard]] bool HasBackgroundWorkLocked() const noexcept
    {
        return !backgroundQueue.empty() || !backgroundDeferredQueue.empty() ||
            !backgroundLargeDeferredQueue.empty();
    }

    [[nodiscard]] bool HasEligibleBackgroundWorkLocked(bool allowHeavy) noexcept
    {
        return HasEligibleInQueueLocked(backgroundQueue, allowHeavy) ||
            HasEligibleInQueueLocked(backgroundDeferredQueue, allowHeavy) ||
            HasEligibleInQueueLocked(backgroundLargeDeferredQueue, allowHeavy);
    }

    // Sample the commit headroom at most once per interval across all workers.
    // Windows reports process-limited available commit as well as system pressure.
    void RefreshCommitPressureLocked(Clock::time_point now) noexcept
    {
        if (now < nextCommitPressurePoll) {
            return;
        }
        nextCommitPressurePoll = now + kCommitPressurePoll;
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof(memory);
        if (!GlobalMemoryStatusEx(&memory)) {
            return; // retain the last successful sample
        }
        constexpr uint64_t MiB = 1024ull * 1024ull;
        const uint64_t reserve = (std::clamp)(uint64_t{memory.ullTotalPageFile} / 20u,
            512u * MiB, 2048u * MiB);
        // Hysteresis prevents workers repeatedly starting/stopping at the limit.
        commitPressure = memory.ullAvailPageFile < (commitPressure ? reserve * 2u : reserve);
    }

    [[nodiscard]] bool IsBackgroundQuietElapsedLocked(Clock::time_point now) const noexcept
    {
        return lastForegroundActivity == Clock::time_point::min() ||
            now >= (lastForegroundActivity + kBgForegroundQuietWindow);
    }

    [[nodiscard]] bool CanStartBackgroundBaseLocked() const noexcept
    {
        const size_t activeNonHigh = activeNormalWorkers + activeBackgroundWorkers;
        return !stopping &&
            !HasHighWorkLocked() &&
            !HasNormalWorkLocked() &&
            activeHighWorkers == 0u &&
            activeNormalWorkers == 0u &&
            HasBackgroundWorkLocked() &&
            activeBackgroundWorkers < maxBackgroundWorkers &&
            activeNonHigh < maxNonHighWorkers;
    }

    void RunWorker()
    {
        // Keep workers at normal priority to avoid priority inversion when
        // recording threads actively wait for cold first-frame PSO compiles.
        for (;;) {
            std::shared_ptr<Job> job;
            bool isBackgroundJob = false;
            bool isNormalJob = false;
            bool isHighJob = false;
            bool isHeavyJob = false;
            {
                std::unique_lock lock(mutex);
                const auto canPickNormal = [&]() noexcept -> bool {
                    const bool allowHeavy = CanStartHeavyComputeLocked(/*isForeground=*/true);
                    const size_t activeNonHigh = activeNormalWorkers + activeBackgroundWorkers;
                    return HasEligibleNormalWorkLocked(allowHeavy) &&
                        (stopping || activeNonHigh < maxNonHighWorkers);
                };
                const auto canPickHigh = [&]() noexcept -> bool {
                    const bool allowHeavy = CanStartHeavyComputeLocked(/*isForeground=*/true);
                    if (!HasEligibleHighWorkLocked(allowHeavy)) {
                        return false;
                    }
                    if (stopping || !HasEligibleNormalWorkLocked(allowHeavy) || reservedNormalWorkers == 0u) {
                        return true;
                    }
                    // When Normal graphics/mesh PSOs are waiting, cap High concurrency so a
                    // compute High-priority flood can never starve Normal graphics compiles.
                    const size_t maxHighWhileNormalWaiting = workerCapacity - reservedNormalWorkers;
                    return activeHighWorkers < maxHighWhileNormalWaiting || !canPickNormal();
                };
                const auto canPickBg = [&]() noexcept -> bool {
                    // Never start background prewarm while foreground work is queued,
                    // actively compiling, or within the post-burst quiet window.
                    const bool allowHeavy = CanStartHeavyComputeLocked(/*isForeground=*/false);
                    return !commitPressure && CanStartBackgroundBaseLocked() &&
                        HasEligibleBackgroundWorkLocked(allowHeavy) &&
                        IsBackgroundQuietElapsedLocked(Clock::now());
                };
                for (;;) {
                    const auto now = Clock::now();
                    RefreshCommitPressureLocked(now);
                    if (stopping || canPickHigh() || canPickNormal() || canPickBg()) {
                        break;
                    }
                    if (commitPressure && (HasHighWorkLocked() || HasNormalWorkLocked() ||
                        CanStartBackgroundBaseLocked())) {
                        // No completion or new request is guaranteed when commit
                        // headroom recovers. Use a timed wait, not a busy loop.
                        workChanged.wait_until(lock, nextCommitPressurePoll);
                    } else if (CanStartBackgroundBaseLocked() &&
                        HasEligibleBackgroundWorkLocked(CanStartHeavyComputeLocked(/*isForeground=*/false)) &&
                        !IsBackgroundQuietElapsedLocked(now)) {
                        workChanged.wait_until(lock, lastForegroundActivity + kBgForegroundQuietWindow);
                    } else {
                        workChanged.wait(lock);
                    }
                }
                const bool allowHeavyFg = CanStartHeavyComputeLocked(/*isForeground=*/true);
                const bool allowHeavyBg = CanStartHeavyComputeLocked(/*isForeground=*/false);
                Queue* queue = nullptr;
                Queue::iterator pickedIt{};
                const auto pickFromPair = [&](Queue& first, Queue& second, bool allowHeavy) noexcept -> bool {
                    auto it = FindEligibleJobLocked(first, allowHeavy);
                    if (it != first.end()) {
                        queue = &first;
                        pickedIt = it;
                        return true;
                    }
                    it = FindEligibleJobLocked(second, allowHeavy);
                    if (it != second.end()) {
                        queue = &second;
                        pickedIt = it;
                        return true;
                    }
                    return false;
                };
                if (canPickHigh()) {
                    if (pickFromPair(highWaitQueue, highQueue, allowHeavyFg)) {
                        ++activeHighWorkers;
                        isHighJob = true;
                    }
                } else if (canPickNormal()) {
                    if (pickFromPair(normalWaitQueue, normalQueue, allowHeavyFg)) {
                        ++activeNormalWorkers;
                        isNormalJob = true;
                    }
                } else if (canPickBg()) {
                    if (pickFromPair(backgroundQueue, backgroundDeferredQueue, allowHeavyBg)) {
                        ++activeBackgroundWorkers;
                        isBackgroundJob = true;
                    } else {
                        auto it = FindEligibleJobLocked(backgroundLargeDeferredQueue, allowHeavyBg);
                        if (it != backgroundLargeDeferredQueue.end()) {
                            queue = &backgroundLargeDeferredQueue;
                            pickedIt = it;
                            ++activeBackgroundWorkers;
                            isBackgroundJob = true;
                        }
                    }
                }
                if (!queue) {
                    if (stopping) {
                        return;
                    }
                    continue;
                }
                job = std::move(*pickedIt);
                queue->erase(pickedIt);
                job->queueKind = JobQueueKind::None;
                if (job->heavyCompute) {
                    ++activeHeavyComputeWorkers;
                    isHeavyJob = true;
                }
            }
            if (isBackgroundJob) {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            }
            Pipeline pso;
            const HRESULT hr = Compile(job->key, job->compile, pso);
            if (isBackgroundJob) {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
            }
            std::vector<CompletionFn> pendingCompletions;
            bool notifyAll = false;
            bool notifyOne = false;
            {
                const std::lock_guard lock(mutex);
                if (isHighJob && activeHighWorkers > 0u) {
                    --activeHighWorkers;
                }
                if (isNormalJob && activeNormalWorkers > 0u) {
                    --activeNormalWorkers;
                }
                if (isBackgroundJob && activeBackgroundWorkers > 0u) {
                    --activeBackgroundWorkers;
                }
                if (isHeavyJob && activeHeavyComputeWorkers > 0u) {
                    --activeHeavyComputeWorkers;
                }
                if (isHighJob || isNormalJob) {
                    lastForegroundActivity = Clock::now();
                }
                const size_t activeNonHigh = activeNormalWorkers + activeBackgroundWorkers;
                const bool hasHigh = HasHighWorkLocked();
                const bool hasNormal = HasNormalWorkLocked();
                if (hasHigh || (hasNormal && activeNonHigh < maxNonHighWorkers)) {
                    const size_t fgCount =
                        highWaitQueue.size() + highQueue.size() +
                        normalWaitQueue.size() + normalQueue.size();
                    notifyAll = isHeavyJob || (fgCount > 1u) || (hasHigh && hasNormal);
                    notifyOne = !notifyAll;
                } else if (CanStartBackgroundBaseLocked()) {
                    notifyOne = true;
                }
                jobs.erase(job->key);
                pendingCompletions.swap(job->completions);
            }
            if (notifyAll) {
                workChanged.notify_all();
            } else if (notifyOne) {
                workChanged.notify_one();
            }
            for (const auto& completion : pendingCompletions) {
                Complete(completion, hr, pso);
            }
            {
                const std::lock_guard doneLock(job->doneMutex);
                job->resultHr = hr;
                job->resultPso = pso;
                job->finished = true;
            }
            job->doneCv.notify_all();
        }
    }

    void RunSaver()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        constexpr auto kBusyDeferInterval = std::chrono::seconds(5);
        constexpr auto kMaxBusyDeferral = std::chrono::seconds(20);
        auto nextWait = kSaveInterval;
        auto deferStart = Clock::time_point::min();
        std::unique_lock lock(mutex);
        while (!lifecycleChanged.wait_for(lock, nextWait, [&] { return stopping; })) {
            const bool activeBurst = HasHighWorkLocked() || HasNormalWorkLocked();
            const auto now = Clock::now();
            if (activeBurst && (deferStart == Clock::time_point::min() || now - deferStart < kMaxBusyDeferral)) {
                if (deferStart == Clock::time_point::min()) {
                    deferStart = now;
                }
                nextWait = kBusyDeferInterval;
                continue;
            }
            deferStart = Clock::time_point::min();
            nextWait = kSaveInterval;
            lock.unlock();
            library->SaveIfDirty();
            lock.lock();
        }
    }

    Queue& QueueForKind(JobQueueKind kind) noexcept
    {
        switch (kind) {
        case JobQueueKind::HighWait:
            return highWaitQueue;
        case JobQueueKind::High:
            return highQueue;
        case JobQueueKind::NormalWait:
            return normalWaitQueue;
        case JobQueueKind::Normal:
            return normalQueue;
        case JobQueueKind::BackgroundLargeDeferred:
            return backgroundLargeDeferredQueue;
        case JobQueueKind::BackgroundDeferred:
            return backgroundDeferredQueue;
        case JobQueueKind::Background:
        default:
            return backgroundQueue;
        }
    }

    static PsoCompilePriority PriorityForKind(JobQueueKind kind) noexcept
    {
        switch (kind) {
        case JobQueueKind::HighWait:
        case JobQueueKind::High:
            return PsoCompilePriority::High;
        case JobQueueKind::NormalWait:
        case JobQueueKind::Normal:
            return PsoCompilePriority::Normal;
        case JobQueueKind::Background:
        case JobQueueKind::BackgroundDeferred:
        case JobQueueKind::BackgroundLargeDeferred:
        default:
            return PsoCompilePriority::BackgroundPrewarm;
        }
    }

    HRESULT SubmitInternal(std::wstring key, const LoadFn& load, CompileFn compile,
                           CompletionFn completion, bool sync, PsoCompilePriority priority,
                           uint32_t waitTimeoutMs, bool deferBehindSmall = false)
    {
        if (key.empty() || key.find(L'\0') != std::wstring::npos || !compile) {
            return E_INVALIDARG;
        }
        if (!TryEnterSubmission()) {
            return HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
        }
        const Submission submission{*this};
        Pipeline pso;
        if (library && SUCCEEDED(library->Status()) && load &&
            SUCCEEDED(load(*library, key.c_str(), pso)) && pso) {
            Complete(completion, S_OK, std::move(pso));
            return S_OK;
        }
        pso.Reset();
        if (sync) {
            std::shared_ptr<Job> waitJob;
            std::shared_ptr<Job> inlineJob;
            bool notifyPromoted = false;
            {
                const std::lock_guard lock(mutex);
                if (stopping) {
                    return HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
                }
                lastForegroundActivity = Clock::now();
                const auto existing = jobs.find(key);
                if (existing != jobs.end()) {
                    waitJob = existing->second;
                    ++waitJob->activeWaiters;
                    if (waitJob->queueKind != JobQueueKind::None) {
                        notifyPromoted = MoveQueuedJob(*waitJob, JobQueueKind::HighWait, true);
                    }
                } else {
                    inlineJob = std::make_shared<Job>();
                    inlineJob->key = std::move(key);
                    inlineJob->queueKind = JobQueueKind::None;
                    inlineJob->priority = PsoCompilePriority::High;
                    jobs.emplace(inlineJob->key, inlineJob);
                }
            }
            if (notifyPromoted) {
                workChanged.notify_all();
            }
            if (waitJob) {
                if (library) {
                    library->RecordInFlightCoalesced();
                }
                HRESULT waitHr = E_FAIL;
                Pipeline waitPso;
                {
                    std::unique_lock doneLock(waitJob->doneMutex);
                    waitJob->doneCv.wait(doneLock, [&] { return waitJob->finished; });
                    waitHr = waitJob->resultHr;
                    waitPso = waitJob->resultPso;
                }
                Complete(completion, waitHr, std::move(waitPso));
                return S_OK;
            }
            const HRESULT hr = Compile(inlineJob->key, compile, pso);
            std::vector<CompletionFn> joinedCompletions;
            {
                const std::lock_guard lock(mutex);
                lastForegroundActivity = Clock::now();
                jobs.erase(inlineJob->key);
                joinedCompletions.swap(inlineJob->completions);
            }
            {
                const std::lock_guard doneLock(inlineJob->doneMutex);
                inlineJob->resultHr = hr;
                inlineJob->resultPso = pso;
                inlineJob->finished = true;
            }
            inlineJob->doneCv.notify_all();
            Complete(completion, hr, pso);
            for (const auto& joined : joinedCompletions) {
                Complete(joined, hr, pso);
            }
            return S_OK;
        }
        const bool isHighPriority = (priority == PsoCompilePriority::High);
        if (waitTimeoutMs > 0u && priority != PsoCompilePriority::BackgroundPrewarm) {
            struct OnceCompletion {
                std::once_flag once;
                CompletionFn fn;
                explicit OnceCompletion(CompletionFn f) : fn(std::move(f)) {}
                void Invoke(HRESULT hr, Pipeline built) noexcept
                {
                    std::call_once(once, [&] {
                        if (fn) {
                            try {
                                fn(hr, std::move(built));
                            } catch (...) {
                                // Caller callback must not terminate compiler or waiter.
                            }
                            fn = nullptr;
                        }
                    });
                }
            };
            auto once = std::make_shared<OnceCompletion>(std::move(completion));
            std::shared_ptr<Job> waitJob;
            bool needNotifyAll = false;
            const JobQueueKind requestedWaitKind =
                isHighPriority ? JobQueueKind::HighWait : JobQueueKind::NormalWait;
            {
                const std::lock_guard lock(mutex);
                if (stopping) {
                    return HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
                }
                lastForegroundActivity = Clock::now();
                const auto existing = jobs.find(key);
                if (existing != jobs.end()) {
                    if (library) {
                        library->RecordInFlightCoalesced();
                    }
                    waitJob = existing->second;
                    waitJob->completions.push_back(
                        [once](HRESULT hr, Pipeline built) { once->Invoke(hr, std::move(built)); });
                    ++waitJob->activeWaiters;
                    if (waitJob->queueKind != JobQueueKind::None) {
                        const JobQueueKind targetKind =
                            (waitJob->priority == PsoCompilePriority::High || isHighPriority)
                                ? JobQueueKind::HighWait
                                : JobQueueKind::NormalWait;
                        if (static_cast<uint8_t>(targetKind) >
                            static_cast<uint8_t>(waitJob->queueKind)) {
                            (void)MoveQueuedJob(*waitJob, targetKind, /*toFront=*/false);
                            needNotifyAll = true;
                        }
                    }
                } else {
                    auto job = std::make_shared<Job>();
                    job->key = std::move(key);
                    job->compile = std::move(compile);
                    job->completions.push_back(
                        [once](HRESULT hr, Pipeline built) { once->Invoke(hr, std::move(built)); });
                    job->priority = priority;
                    job->heavyCompute = g_submitHeavyCompute;
                    const auto entry = jobs.emplace(job->key, job).first;
                    auto& targetQueue = QueueForKind(requestedWaitKind);
                    try {
                        targetQueue.push_back(job);
                    } catch (...) {
                        jobs.erase(entry);
                        throw;
                    }
                    job->position = std::prev(targetQueue.end());
                    job->queueKind = requestedWaitKind;
                    job->activeWaiters = 1u;
                    waitJob = std::move(job);
                    needNotifyAll = true;
                }
            }
            if (needNotifyAll) {
                workChanged.notify_all();
            }
            // If this waiter times out while the job is still queued, release its
            // active-waiter claim so remaining active waiters are not stalled behind
            // a draw that already skipped.
            struct WaiterDemoteGuard {
                Impl& owner;
                std::shared_ptr<Job>& job;
                bool finished = false;
                ~WaiterDemoteGuard()
                {
                    if (finished || !job) {
                        return;
                    }
                    const std::lock_guard lock(owner.mutex);
                    if (job->activeWaiters > 0u) {
                        --job->activeWaiters;
                    }
                    if (job->activeWaiters == 0u) {
                        if (job->queueKind == JobQueueKind::HighWait) {
                            (void)owner.MoveQueuedJob(*job, JobQueueKind::High, /*toFront=*/true);
                        } else if (job->queueKind == JobQueueKind::NormalWait) {
                            (void)owner.MoveQueuedJob(*job, JobQueueKind::Normal, /*toFront=*/true);
                        }
                    }
                }
            } waiterGuard{*this, waitJob, false};

            // Account shared per-frame wait budget on deduplicated wall-clock slices so
            // concurrent recording threads do not multiply-charge the same wait window.
            const bool useSharedBudget = (ConfiguredFramePsoWaitBudgetMs() > 0u);
            const PsoBudgetBucket bucket =
                isHighPriority ? PsoBudgetBucket::ScreenPassGraphics : PsoBudgetBucket::NormalGraphics;
            const uint64_t totalRequestedUs = static_cast<uint64_t>(waitTimeoutMs) * 1000ull;
            const uint64_t kWaitSliceUs = isHighPriority ? 50000ull : 25000ull;
            const auto waitBegin = Clock::now();
            bool finished = false;
            HRESULT waitHr = E_FAIL;
            Pipeline waitPso;
            while (!finished) {
                const uint64_t totalWaitedUs = ElapsedUs(waitBegin);
                if (totalWaitedUs >= totalRequestedUs) {
                    break;
                }
                const uint64_t wantUs = (std::min)(kWaitSliceUs, totalRequestedUs - totalWaitedUs);
                if (useSharedBudget) {
                    ScopedBucketWaitSlice slice(bucket, wantUs);
                    if (slice.grantedUs == 0ull) {
                        break;
                    }
                    std::unique_lock doneLock(waitJob->doneMutex);
                    finished = waitJob->doneCv.wait_for(
                        doneLock, std::chrono::microseconds(slice.grantedUs),
                        [&] { return waitJob->finished; });
                    if (finished) {
                        waitHr = waitJob->resultHr;
                        waitPso = waitJob->resultPso;
                    }
                } else {
                    std::unique_lock doneLock(waitJob->doneMutex);
                    finished = waitJob->doneCv.wait_for(
                        doneLock, std::chrono::microseconds(wantUs),
                        [&] { return waitJob->finished; });
                    if (finished) {
                        waitHr = waitJob->resultHr;
                        waitPso = waitJob->resultPso;
                    }
                }
            }
            // A completion can race the last budget check.
            if (!finished) {
                const std::lock_guard doneLock(waitJob->doneMutex);
                finished = waitJob->finished;
                if (finished) {
                    waitHr = waitJob->resultHr;
                    waitPso = waitJob->resultPso;
                }
            }
            if (finished) {
                waiterGuard.finished = true;
                once->Invoke(waitHr, std::move(waitPso));
                return S_OK;
            }
            return S_FALSE;
        }
        bool notifyAll = false;
        bool notifyOne = false;
        const JobQueueKind targetKind =
            (priority == PsoCompilePriority::High)
                ? JobQueueKind::High
                : ((priority == PsoCompilePriority::Normal)
                    ? JobQueueKind::Normal
                    : (deferBehindSmall
                        ? (g_backgroundSubmitLargeDeferred ? JobQueueKind::BackgroundLargeDeferred
                                                           : JobQueueKind::BackgroundDeferred)
                        : JobQueueKind::Background));
        {
            const std::lock_guard lock(mutex);
            if (stopping) {
                return HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
            }
            if (priority != PsoCompilePriority::BackgroundPrewarm) {
                lastForegroundActivity = Clock::now();
            }
            const auto existing = jobs.find(key);
            if (existing != jobs.end()) {
                if (library) {
                    library->RecordInFlightCoalesced();
                }
                if (completion) {
                    existing->second->completions.push_back(std::move(completion));
                }
                if (existing->second->queueKind != JobQueueKind::None &&
                    static_cast<uint8_t>(existing->second->queueKind) <
                    static_cast<uint8_t>(targetKind)) {
                    notifyAll = MoveQueuedJob(*existing->second, targetKind, isHighPriority);
                }
            } else {
                auto job = std::make_shared<Job>();
                job->key = std::move(key);
                job->compile = std::move(compile);
                if (completion) {
                    job->completions.push_back(std::move(completion));
                }
                job->priority = priority;
                job->heavyCompute = g_submitHeavyCompute;
                const auto entry = jobs.emplace(job->key, job).first;
                auto& queue = QueueForKind(targetKind);
                try {
                    queue.push_back(job);
                } catch (...) {
                    jobs.erase(entry);
                    throw;
                }
                job->position = std::prev(queue.end());
                job->queueKind = targetKind;
                if (priority != PsoCompilePriority::BackgroundPrewarm) {
                    notifyAll = true;
                } else if (CanStartBackgroundBaseLocked()) {
                    notifyOne = true;
                }
            }
        }
        if (notifyAll) {
            workChanged.notify_all();
        } else if (notifyOne) {
            workChanged.notify_one();
        }
        return S_FALSE;
    }

    // Requires mutex and a job that is still queued.
    // Returns true when the job moved to a strictly higher queue tier.
    bool MoveQueuedJob(Job& job, JobQueueKind targetKind, bool toFront)
    {
        if (job.queueKind == JobQueueKind::None || targetKind == JobQueueKind::None) {
            return false;
        }
        const JobQueueKind oldKind = job.queueKind;
        const bool increased = static_cast<uint8_t>(targetKind) > static_cast<uint8_t>(oldKind);
        Queue& source = QueueForKind(oldKind);
        Queue& dest = QueueForKind(targetKind);
        const auto destination = toFront ? dest.begin() : dest.end();
        if (&source == &dest) {
            if (toFront && job.position == dest.begin()) {
                return false;
            }
            if (!toFront && std::next(job.position) == dest.end()) {
                return false;
            }
        }
        dest.splice(destination, source, job.position);
        job.queueKind = targetKind;
        job.priority = PriorityForKind(targetKind);
        return increased;
    }

    bool PriorityPromote(const std::wstring& key, bool highPriority)
    {
        bool increased = false;
        {
            const std::lock_guard lock(mutex);
            const auto job = jobs.find(key);
            if (job == jobs.end() || job->second->queueKind == JobQueueKind::None) {
                return false;
            }
            const JobQueueKind targetKind = highPriority ||
                job->second->priority == PsoCompilePriority::High
                ? JobQueueKind::HighWait : JobQueueKind::NormalWait;
            if (job->second->queueKind >= targetKind) {
                return true;
            }
            lastForegroundActivity = Clock::now();
            increased = MoveQueuedJob(*job->second, targetKind, false);
        }
        if (increased) {
            workChanged.notify_all();
        }
        return true;
    }

    bool PriorityPromoteAtLeast(const std::wstring& key, PsoCompilePriority minPriority)
    {
        bool increased = false;
        {
            const std::lock_guard lock(mutex);
            const auto job = jobs.find(key);
            if (job == jobs.end() || job->second->queueKind == JobQueueKind::None) {
                return false;
            }
            if (static_cast<uint8_t>(job->second->priority) >= static_cast<uint8_t>(minPriority)) {
                return false;
            }
            const JobQueueKind targetKind =
                (minPriority == PsoCompilePriority::High)
                    ? (job->second->activeWaiters > 0u ? JobQueueKind::HighWait : JobQueueKind::High)
                    : ((minPriority == PsoCompilePriority::Normal)
                        ? (job->second->activeWaiters > 0u ? JobQueueKind::NormalWait : JobQueueKind::Normal)
                        : JobQueueKind::Background);
            if (minPriority != PsoCompilePriority::BackgroundPrewarm) {
                lastForegroundActivity = Clock::now();
            }
            increased = MoveQueuedJob(
                *job->second, targetKind, minPriority == PsoCompilePriority::High);
        }
        if (increased) {
            workChanged.notify_all();
        }
        return true;
    }

    HRESULT Shutdown() noexcept
    {
        std::call_once(stopOnce, [&] {
            std::vector<std::pair<std::shared_ptr<Job>, std::vector<CompletionFn>>> cancelledBg;
            {
                const std::lock_guard lock(mutex);
                stopping = true;
                submissionState.fetch_or(kStoppingBit, std::memory_order_acq_rel);
                const auto drainBackground = [&](Queue& bgQueue) {
                    while (!bgQueue.empty()) {
                        auto job = std::move(bgQueue.front());
                        bgQueue.pop_front();
                        job->queueKind = JobQueueKind::None;
                        jobs.erase(job->key);
                        std::vector<CompletionFn> comps;
                        comps.swap(job->completions);
                        cancelledBg.emplace_back(std::move(job), std::move(comps));
                    }
                };
                drainBackground(backgroundQueue);
                drainBackground(backgroundDeferredQueue);
                drainBackground(backgroundLargeDeferredQueue);
            }
            const HRESULT cancelHr = HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
            for (auto& [job, comps] : cancelledBg) {
                {
                    const std::lock_guard doneLock(job->doneMutex);
                    job->resultHr = cancelHr;
                    job->resultPso.Reset();
                    job->finished = true;
                }
                job->doneCv.notify_all();
                for (const auto& completion : comps) {
                    Complete(completion, cancelHr, {});
                }
            }
            workChanged.notify_all();
            lifecycleChanged.notify_all();
            if (saver.joinable()) {
                saver.join();
            }
            for (auto& worker : workers) {
                worker.join();
            }
            {
                std::unique_lock lock(mutex);
                lifecycleChanged.wait(lock, [&] {
                    return (submissionState.load(std::memory_order_acquire) & kCountMask) == 0ull;
                });
            }
            if (library && SUCCEEDED(library->Status())) {
                shutdownResult = library->SaveIfDirty(true);
            }
        });
        return shutdownResult;
    }
};

AsyncPsoCompiler::AsyncPsoCompiler(std::shared_ptr<TranslatedPipelineLibrary> library, unsigned workerCount)
    : impl_(std::make_unique<Impl>(std::move(library), workerCount))
{
}

AsyncPsoCompiler::~AsyncPsoCompiler()
{
    Shutdown();
}

HRESULT AsyncPsoCompiler::Submit(std::wstring key, const LoadFn& load, CompileFn compile,
     CompletionFn completion, bool sync, bool highPriority, uint32_t waitTimeoutMs) noexcept
try
{
    const PsoCompilePriority prio = highPriority ? PsoCompilePriority::High : PsoCompilePriority::Normal;
    return impl_->SubmitInternal(
        std::move(key), load, std::move(compile), std::move(completion), sync, prio, waitTimeoutMs);
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT AsyncPsoCompiler::SubmitBackground(
    std::wstring key, const LoadFn& load, CompileFn compile, CompletionFn completion,
    bool deferBehindSmall) noexcept
try
{
    return impl_->SubmitInternal(
        std::move(key), load, std::move(compile), std::move(completion),
        /*sync=*/false, PsoCompilePriority::BackgroundPrewarm, 0u, deferBehindSmall);
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT AsyncPsoCompiler::SubmitWithPriority(
    std::wstring key, const LoadFn& load, CompileFn compile, CompletionFn completion,
    PsoCompilePriority priority, uint32_t waitTimeoutMs) noexcept
try
{
    const uint32_t effectiveWait =
        (priority == PsoCompilePriority::BackgroundPrewarm) ? 0u : waitTimeoutMs;
    return impl_->SubmitInternal(
        std::move(key), load, std::move(compile), std::move(completion),
        /*sync=*/false, priority, effectiveWait);
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

void AsyncPsoCompiler::NotifyPresentFrameEnd() noexcept
{
    pc_compat::translated_shader_cache::NotifyPresentFrameEnd();
}

void AsyncPsoCompiler::ResetFramePsoWaitBudget() noexcept
{
    pc_compat::translated_shader_cache::NotifyPresentFrameEnd();
}

bool AsyncPsoCompiler::PriorityPromote(const std::wstring& key, bool highPriority) noexcept
try
{
    return impl_->PriorityPromote(key, highPriority);
}
catch (...) {
    return false;
}

bool AsyncPsoCompiler::PriorityPromoteAtLeast(
    const std::wstring& key, PsoCompilePriority minPriority) noexcept
try
{
    return impl_->PriorityPromoteAtLeast(key, minPriority);
}
catch (...) {
    return false;
}

HRESULT AsyncPsoCompiler::Shutdown() noexcept
{
    return impl_->Shutdown();
}

struct LazyComputePsoHandle::Impl {
    std::mutex entryMutex;
    std::condition_variable readyCv;
    LazyComputeDescriptor desc;
    ID3D12Device* deviceIdentity = nullptr;
    std::atomic<bool> materialized{false};
    std::atomic<bool> inFlight{false};
    std::atomic<bool> claimed{false};
    bool permanentlyFailed = false;
    HRESULT lastHr = S_FALSE;
    std::wstring inFlightKey;
    std::shared_ptr<const MaterializedComputePso> result;

    explicit Impl(LazyComputeDescriptor d)
        : desc(std::move(d)),
          deviceIdentity(desc.device.Get())
    {
    }

    bool PublishResult(std::shared_ptr<const MaterializedComputePso> built, HRESULT hr) noexcept
    {
        bool changed = false;
        {
            const std::lock_guard lock(entryMutex);
            inFlight.store(false, std::memory_order_release);
            inFlightKey.clear();
            if (!materialized.load(std::memory_order_relaxed) && !permanentlyFailed) {
                lastHr = hr;
                if (SUCCEEDED(hr) && built && built->pipeline && built->rootSignature && built->plan) {
                    result = std::move(built);
                    materialized.store(true, std::memory_order_release);
                    desc = {};
                    changed = true;
                } else {
                    permanentlyFailed = true;
                    desc = {};
                    changed = true;
                }
            }
        }
        readyCv.notify_all();
        return changed;
    }

    void CancelInFlight() noexcept
    {
        {
            const std::lock_guard lock(entryMutex);
            inFlight.store(false, std::memory_order_release);
            inFlightKey.clear();
        }
        readyCv.notify_all();
    }

    std::shared_ptr<const MaterializedComputePso> WaitForInFlight(
        bool syncOnMiss,
        const std::shared_ptr<AsyncPsoCompiler>& compilerKeep,
        const std::wstring& keyCopy,
        bool* outJustMaterialized,
        HRESULT* outHr,
        bool& outStillInFlight) noexcept
    {
        outStillInFlight = false;
        // Never hold entryMutex across PriorityPromote or wait budget queries.
        constexpr auto bucket = PsoBudgetBucket::ComputeCompile;
        // A demanded compute dispatch can produce data consumed by subsequent
        // commands. Unlike optional graphics prewarm, it must not disappear
        // merely because a per-frame compilation budget was exhausted.
        // Bound the wait per demanded PSO, independent of Present cadence.
        const bool strict = syncOnMiss && StrictComputePsoDemand();
        constexpr uint64_t kDemandTimeoutUs = 30000000ull;
        const uint64_t totalCapUs = !syncOnMiss ? 0ull :
            (strict ? kDemandTimeoutUs : RemainingBucketBudgetUs(bucket));
        if (compilerKeep && !keyCopy.empty()) {
            if (totalCapUs > 0ull) {
                (void)compilerKeep->PriorityPromote(keyCopy, /*highPriority=*/true);
            } else {
                (void)compilerKeep->PriorityPromoteAtLeast(keyCopy, PsoCompilePriority::Normal);
            }
        }
        // Charge elapsed waits for telemetry/budget accounting. Only strict
        // demand mode bypasses the shared budget as a correctness gate.
        constexpr uint64_t kWaitSliceUs = 50000ull;
        const auto waitBegin = Clock::now();
        for (;;) {
            const uint64_t totalWaitedUs = ElapsedUs(waitBegin);
            if (totalWaitedUs >= totalCapUs) {
                break;
            }
            if (materialized.load(std::memory_order_acquire) ||
                !inFlight.load(std::memory_order_acquire)) {
                break;
            }
            const uint64_t wantUs = (std::min)(kWaitSliceUs, totalCapUs - totalWaitedUs);
            auto waitSlice = [&](uint64_t us) {
                std::unique_lock<std::mutex> lock(entryMutex);
                return readyCv.wait_for(lock, std::chrono::microseconds(us), [&] {
                    return materialized.load(std::memory_order_relaxed) ||
                        permanentlyFailed ||
                        !inFlight.load(std::memory_order_relaxed);
                });
            };
            bool done = false;
            if (strict) {
                const auto sliceStart = Clock::now();
                done = waitSlice(wantUs);
                ConsumeBucketBudgetDirectUs(bucket, ElapsedUs(sliceStart));
            } else {
                ScopedBucketWaitSlice slice(bucket, wantUs);
                if (!slice.grantedUs) break;
                done = waitSlice(slice.grantedUs);
            }
            if (done) {
                break;
            }
        }
        std::shared_ptr<const MaterializedComputePso> ready;
        bool isFailed = false;
        HRESULT failHr = S_FALSE;
        {
            const std::lock_guard lock(entryMutex);
            if (materialized.load(std::memory_order_relaxed)) {
                if (outJustMaterialized && !claimed.exchange(true, std::memory_order_acq_rel)) {
                    *outJustMaterialized = true;
                }
                ready = result;
            } else if (permanentlyFailed) {
                isFailed = true;
                failHr = lastHr;
            } else {
                outStillInFlight = inFlight.load(std::memory_order_relaxed);
            }
        }
        if (ready) {
            if (outHr) {
                *outHr = S_OK;
            }
            return ready;
        }
        if (isFailed) {
            if (outHr) {
                *outHr = failHr;
            }
            return nullptr;
        }
        if (outHr) {
            *outHr = outStillInFlight
                ? (strict ? HRESULT_FROM_WIN32(WAIT_TIMEOUT) : E_PENDING)
                : S_FALSE;
        }
        return nullptr;
    }
};

LazyComputePsoHandle::LazyComputePsoHandle(LazyComputeDescriptor desc)
    : impl_(std::make_unique<Impl>(std::move(desc)))
{
}

LazyComputePsoHandle::~LazyComputePsoHandle() = default;

ID3D12Device* LazyComputePsoHandle::Device() const noexcept
{
    return impl_->deviceIdentity;
}

bool LazyComputePsoHandle::IsMaterialized() const noexcept
{
    return impl_->materialized.load(std::memory_order_acquire);
}

std::shared_ptr<const MaterializedComputePso> LazyComputePsoHandle::GetIfReady() const noexcept
{
    if (!impl_->materialized.load(std::memory_order_acquire)) {
        return nullptr;
    }
    const std::lock_guard lock(impl_->entryMutex);
    return impl_->result;
}

HRESULT LazyComputePsoHandle::EnqueueBackgroundPrewarm() noexcept
try
{
    if (impl_->materialized.load(std::memory_order_acquire)) {
        return S_OK;
    }
    std::weak_ptr<LazyComputePsoHandle> weakSelf = weak_from_this();
    if (weakSelf.expired()) {
        return E_INVALIDARG;
    }
    ComPtr<ID3D12Device> deviceKeep;
    const PackIndexEntry* entry = nullptr;
    const PackCache* packPtr = nullptr;
    std::shared_ptr<TranslatedPipelineLibrary> lib;
    std::shared_ptr<AsyncPsoCompiler> compilerKeep;
    std::wstring cacheKey;
    {
        const std::lock_guard lock(impl_->entryMutex);
        if (impl_->materialized.load(std::memory_order_relaxed)) {
            return S_OK;
        }
        if (impl_->permanentlyFailed) {
            return impl_->lastHr;
        }
        if (impl_->inFlight.load(std::memory_order_relaxed)) {
            return S_FALSE;
        }
        packPtr = impl_->desc.pack ? impl_->desc.pack : &PackCache::DefaultInstance();
        deviceKeep = impl_->desc.device;
        entry = impl_->desc.entry;
        lib = impl_->desc.library;
        compilerKeep = impl_->desc.compiler;
        if (!deviceKeep || !entry || !compilerKeep || !packPtr->IsLoaded()) {
            return S_FALSE;
        }
        cacheKey = BuildComputeCacheKeyFromEntry(*entry);
        if (cacheKey.empty()) {
            return S_FALSE;
        }
        impl_->inFlight.store(true, std::memory_order_release);
        impl_->inFlightKey = cacheKey;
    }

    struct InFlightRollback {
        LazyComputePsoHandle::Impl* impl = nullptr;
        bool armed = true;
        ~InFlightRollback()
        {
            if (armed && impl) {
                impl->CancelInFlight();
            }
        }
    } rollback{impl_.get(), true};

    struct WorkerBuildState {
        ComPtr<ID3D12RootSignature> root;
        std::shared_ptr<const TranslatedComputePlan> plan;
        bool fromCache = false;
        bool fromDedup = false;
        bool ran = false;
    };
    auto buildState = std::make_shared<WorkerBuildState>();
    std::wstring submitKey(cacheKey);
    std::wstring workerKey(cacheKey);

    // entryMutex is unlocked across SubmitBackground; zero disk I/O runs on the caller thread.
    // Order background prewarm work so warm .psolib-eligible small compute shaders drain first,
    // followed by small cold-compiling static-sampler or BVH-disabled trace shaders, and
    // finally >128 KiB shaders (using stable pack metadata, never title-specific names).
    const bool allowDiskStaticSamplers = lib && lib->StaticSamplerDiskCacheAllowed();
    const bool isLargePrewarm = entry->recordSize > kLargePrewarmRecordBytes;
    const bool isColdStaticSamplerPrewarm =
        ((entry->featureMask & kFeatStaticSamplers) != 0u) &&
        !allowDiskStaticSamplers;
    const bool isBvhTracePrewarm =
        (entry->featureMask & kFeatBvhEmptyBranch) != 0u;
    const bool isBvhDisabledPrewarm = isBvhTracePrewarm && !BvhRuntimeEnabled();
    const bool hasWarmDiskLibrary =
        lib && SUCCEEDED(lib->Status()) && (lib->Telemetry().blobBytes > 0ull);
    const bool deferBehindSmall =
        isLargePrewarm || isBvhTracePrewarm || (hasWarmDiskLibrary && isColdStaticSamplerPrewarm);
    struct LargeDeferredScope {
        bool prev = false;
        explicit LargeDeferredScope(bool enable) noexcept : prev(g_backgroundSubmitLargeDeferred)
        {
            g_backgroundSubmitLargeDeferred = enable;
        }
        ~LargeDeferredScope() { g_backgroundSubmitLargeDeferred = prev; }
    } largeDeferredScope((isLargePrewarm || isBvhDisabledPrewarm) && hasWarmDiskLibrary);
    HeavyComputeSubmitScope heavyScope(isLargePrewarm || isBvhTracePrewarm);
    const HRESULT subHr = compilerKeep->SubmitBackground(
        std::move(submitKey),
        /*load=*/nullptr,
        [weakSelf, deviceKeep, entry, packPtr, lib, buildState, allowDiskStaticSamplers,
         keyForWorker = std::move(workerKey)](ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
            auto strong = weakSelf.lock();
            if (!strong) {
                return E_ABORT;
            }
            buildState->ran = true;
            if (auto ready = strong->GetIfReady()) {
                buildState->root = ready->rootSignature;
                buildState->plan = ready->plan;
                buildState->fromCache = ready->loadedFromCache;
                buildState->fromDedup = ready->loadedFromDedup;
                outPso = ready->pipeline;
                if (g_activeCompileOutcome) {
                    g_activeCompileOutcome->resolvedFromCache = true;
                }
                return S_OK;
            }
            ComPtr<ID3D12RootSignature> root;
            std::shared_ptr<const TranslatedComputePlan> plan;
            std::vector<uint8_t> dxil;
            const HRESULT prepHr = packPtr->PrepareComputeFromEntry(
                deviceKeep.Get(), *entry, root, plan, dxil);
            if (FAILED(prepHr) || !root || !plan || dxil.empty()) {
                return FAILED(prepHr) ? prepHr : E_FAIL;
            }
            D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
            d.pRootSignature = root.Get();
            d.CS = {dxil.data(), dxil.size()};
            const uint64_t fp = TranslatedPipelineLibrary::FingerprintComputeDesc(d);
            // Use the same root-scoped static-sampler key as Resolve() for library/dedup
            // lookup and storage, while keeping keyForWorker as the compiler job key.
            std::wstring libKey = keyForWorker;
            if ((plan->featureMask & kFeatStaticSamplers) != 0u) {
                wchar_t baseKeyBuf[96]{};
                detail::FormatPsoCacheKeyName(
                    baseKeyBuf, L'C', plan->sourceSha256, nullptr, static_cast<uint64_t>(plan->featureMask));
                libKey.assign(baseKeyBuf);
                AppendStaticSamplerRootScopedSuffix(libKey, root.Get(), allowDiskStaticSamplers);
            }
            if (lib && SUCCEEDED(lib->Status())) {
                bool dedup = false;
                if (SUCCEEDED(lib->TryLoadCompute(
                        libKey.c_str(), d, IID_PPV_ARGS(outPso.GetAddressOf()), &dedup)) &&
                    outPso) {
                    buildState->root = std::move(root);
                    buildState->plan = std::move(plan);
                    buildState->fromCache = true;
                    buildState->fromDedup = dedup;
                    if (g_activeCompileOutcome) {
                        g_activeCompileOutcome->resolvedFromCache = true;
                    }
                    return S_OK;
                }
            }
            const HRESULT hr = deviceKeep->CreateComputePipelineState(
                &d, IID_PPV_ARGS(outPso.GetAddressOf()));
            if (SUCCEEDED(hr) && outPso) {
                if (lib) {
                    (void)lib->StorePipelineWithFingerprint(libKey.c_str(), outPso.Get(), fp);
                    if (g_activeCompileOutcome) {
                        g_activeCompileOutcome->storedLibrary = lib.get();
                    }
                }
                buildState->root = std::move(root);
                buildState->plan = std::move(plan);
            }
            return hr;
        },
        [weakSelf, packPtr, lib, buildState](HRESULT hr, ComPtr<ID3D12PipelineState> built) {
            auto strong = weakSelf.lock();
            if (!strong) {
                return;
            }
            if (hr == HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS) || hr == E_ABORT) {
                strong->impl_->CancelInFlight();
                return;
            }
            if (SUCCEEDED(hr) && built) {
                if (!buildState->ran || !buildState->root || !buildState->plan) {
                    strong->impl_->CancelInFlight();
                    return;
                }
                auto mat = std::make_shared<MaterializedComputePso>();
                mat->pipeline = std::move(built);
                mat->rootSignature = std::move(buildState->root);
                mat->plan = std::move(buildState->plan);
                mat->loadedFromCache = buildState->fromCache;
                mat->loadedFromDedup = buildState->fromDedup;
                if (strong->impl_->PublishResult(std::move(mat), S_OK)) {
                    packPtr->NoteExternalComputePsoResult(true, buildState->fromCache);
                    packPtr->NoteLazyMaterialized(buildState->fromCache, buildState->fromDedup);
                    if (lib) {
                        lib->NoteLazyMaterialized(buildState->fromCache, buildState->fromDedup);
                        lib->NotePrewarmCompleted();
                    }
                }
            } else {
                if (strong->impl_->PublishResult(nullptr, FAILED(hr) ? hr : E_FAIL)) {
                    packPtr->NoteExternalComputePsoResult(false, false);
                }
            }
        },
        deferBehindSmall);
    if (FAILED(subHr)) {
        return subHr;
    }
    rollback.armed = false;
    if (lib) {
        lib->NotePrewarmSubmitted();
    }
    return subHr;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

void LazyComputePsoHandle::PromotePrewarmOnBind() noexcept
try
{
    if (impl_->materialized.load(std::memory_order_acquire)) return;
    // Avoid repeatedly preparing DXIL or synthesizing roots on the recording
    // thread. The existing worker job owns all preparation and compilation.
    if (!impl_->inFlight.load(std::memory_order_acquire)) {
        (void)EnqueueBackgroundPrewarm();
    }
    std::shared_ptr<AsyncPsoCompiler> compiler;
    std::wstring key;
    {
        const std::lock_guard lock(impl_->entryMutex);
        if (!impl_->inFlight.load(std::memory_order_relaxed)) return;
        compiler = impl_->desc.compiler;
        key = impl_->inFlightKey;
    }
    if (compiler && !key.empty()) {
        (void)compiler->PriorityPromoteAtLeast(key, PsoCompilePriority::Normal);
    }
}
catch (...) {
    // This is a best-effort hint; Resolve still handles demand and errors.
}

std::shared_ptr<const MaterializedComputePso> LazyComputePsoHandle::Resolve(
    bool syncOnMiss,
    bool* outJustMaterialized,
    HRESULT* outHr) noexcept
try
{
    if (outJustMaterialized) {
        *outJustMaterialized = false;
    }
    if (outHr) {
        *outHr = S_OK;
    }
    if (impl_->materialized.load(std::memory_order_acquire)) {
        const std::lock_guard lock(impl_->entryMutex);
        if (outJustMaterialized && !impl_->claimed.exchange(true, std::memory_order_acq_rel)) {
            *outJustMaterialized = true;
        }
        return impl_->result;
    }

    ComPtr<ID3D12Device> deviceKeep;
    const PackIndexEntry* entry = nullptr;
    const PackCache* packPtr = nullptr;
    std::shared_ptr<TranslatedPipelineLibrary> lib;
    std::shared_ptr<AsyncPsoCompiler> compilerKeep;
    {
        std::unique_lock<std::mutex> lock(impl_->entryMutex);
        if (impl_->materialized.load(std::memory_order_relaxed)) {
            if (outJustMaterialized && !impl_->claimed.exchange(true, std::memory_order_acq_rel)) {
                *outJustMaterialized = true;
            }
            return impl_->result;
        }
        if (impl_->permanentlyFailed) {
            if (outHr) {
                *outHr = impl_->lastHr;
            }
            return nullptr;
        }
        if (impl_->inFlight.load(std::memory_order_acquire)) {
            std::wstring keyCopy = impl_->inFlightKey;
            std::shared_ptr<AsyncPsoCompiler> inFlightCompiler = impl_->desc.compiler;
            lock.unlock();
            bool stillInFlight = false;
            if (auto ready = impl_->WaitForInFlight(
                    syncOnMiss, inFlightCompiler, keyCopy, outJustMaterialized, outHr, stillInFlight)) {
                return ready;
            }
            if (stillInFlight) {
                return nullptr;
            }
            lock.lock();
            if (impl_->materialized.load(std::memory_order_relaxed)) {
                if (outJustMaterialized && !impl_->claimed.exchange(true, std::memory_order_acq_rel)) {
                    *outJustMaterialized = true;
                }
                if (outHr) {
                    *outHr = S_OK;
                }
                return impl_->result;
            }
            if (impl_->permanentlyFailed) {
                if (outHr) {
                    *outHr = impl_->lastHr;
                }
                return nullptr;
            }
        }

        packPtr = impl_->desc.pack ? impl_->desc.pack : &PackCache::DefaultInstance();
        deviceKeep = impl_->desc.device;
        entry = impl_->desc.entry;
        lib = impl_->desc.library;
        compilerKeep = impl_->desc.compiler;
        if (!deviceKeep || !entry || !packPtr->IsLoaded()) {
            impl_->permanentlyFailed = true;
            impl_->lastHr = E_INVALIDARG;
            impl_->desc = {};
            if (outHr) {
                *outHr = E_INVALIDARG;
            }
            return nullptr;
        }
    }

    const PackCache& pack = *packPtr;
    ComPtr<ID3D12RootSignature> translatedRoot;
    std::shared_ptr<const TranslatedComputePlan> plan;
    auto dxil = std::make_shared<std::vector<uint8_t>>();
    const HRESULT prepHr = pack.PrepareComputeFromEntry(
        deviceKeep.Get(), *entry, translatedRoot, plan, *dxil);
    if (FAILED(prepHr) || !translatedRoot || !plan || dxil->empty()) {
        const HRESULT failHr = FAILED(prepHr) ? prepHr : E_FAIL;
        bool firstFail = false;
        {
            std::unique_lock<std::mutex> lock(impl_->entryMutex);
            if (impl_->materialized.load(std::memory_order_relaxed)) {
                if (outJustMaterialized && !impl_->claimed.exchange(true, std::memory_order_acq_rel)) {
                    *outJustMaterialized = true;
                }
                return impl_->result;
            }
            if (!impl_->permanentlyFailed) {
                impl_->permanentlyFailed = true;
                impl_->lastHr = failHr;
                impl_->desc = {};
                firstFail = true;
            }
            if (outHr) {
                *outHr = impl_->lastHr;
            }
        }
        if (firstFail) {
            impl_->readyCv.notify_all();
            pack.NoteExternalComputePsoResult(false, false);
        }
        return nullptr;
    }

    wchar_t keyBuf[96]{};
    detail::FormatPsoCacheKeyName(
        keyBuf, L'C', plan->sourceSha256, nullptr, static_cast<uint64_t>(plan->featureMask));
    std::wstring cacheKey(keyBuf);
    const bool allowDiskStaticSamplers = lib && lib->StaticSamplerDiskCacheAllowed();
    if ((plan->featureMask & kFeatStaticSamplers) != 0u) {
        AppendStaticSamplerRootScopedSuffix(cacheKey, translatedRoot.Get(), allowDiskStaticSamplers);
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC nativeDesc{};
    nativeDesc.pRootSignature = translatedRoot.Get();
    nativeDesc.CS = {dxil->data(), dxil->size()};
    const uint64_t descFingerprint = TranslatedPipelineLibrary::FingerprintComputeDesc(nativeDesc);

    if (lib && SUCCEEDED(lib->Status())) {
        ComPtr<ID3D12PipelineState> cachedPso;
        bool fromDedup = false;
        if (SUCCEEDED(lib->TryLoadCompute(
                cacheKey.c_str(), nativeDesc, IID_PPV_ARGS(cachedPso.GetAddressOf()), &fromDedup)) &&
            cachedPso) {
            auto mat = std::make_shared<MaterializedComputePso>();
            mat->pipeline = std::move(cachedPso);
            mat->rootSignature = std::move(translatedRoot);
            mat->plan = std::move(plan);
            mat->loadedFromCache = true;
            mat->loadedFromDedup = fromDedup;
            std::shared_ptr<const MaterializedComputePso> publishedMat;
            bool didPublish = false;
            {
                std::unique_lock<std::mutex> lock(impl_->entryMutex);
                if (impl_->materialized.load(std::memory_order_relaxed)) {
                    publishedMat = impl_->result;
                    if (outJustMaterialized && !impl_->claimed.exchange(true, std::memory_order_acq_rel)) {
                        *outJustMaterialized = true;
                    }
                } else {
                    impl_->result = mat;
                    impl_->lastHr = S_OK;
                    impl_->materialized.store(true, std::memory_order_release);
                    impl_->claimed.store(true, std::memory_order_release);
                    impl_->desc = {};
                    publishedMat = std::move(mat);
                    didPublish = true;
                    if (outJustMaterialized) {
                        *outJustMaterialized = true;
                    }
                }
            }
            if (didPublish) {
                impl_->readyCv.notify_all();
                pack.NoteExternalComputePsoResult(true, true);
                pack.NoteLazyMaterialized(true, fromDedup);
                lib->NoteLazyMaterialized(true, fromDedup);
            }
            return publishedMat;
        }
    }

    if (compilerKeep && !weak_from_this().expired()) {
        std::weak_ptr<LazyComputePsoHandle> weakSelf = weak_from_this();
        auto fromLibFlag = std::make_shared<std::atomic<bool>>(false);
        auto fromDedupFlag = std::make_shared<std::atomic<bool>>(false);
        auto compileRanFlag = std::make_shared<std::atomic<bool>>(false);
        std::wstring submitKey(cacheKey);
        std::wstring completionKey(cacheKey);
        {
            std::unique_lock<std::mutex> lock(impl_->entryMutex);
            if (impl_->materialized.load(std::memory_order_relaxed)) {
                if (outJustMaterialized && !impl_->claimed.exchange(true, std::memory_order_acq_rel)) {
                    *outJustMaterialized = true;
                }
                return impl_->result;
            }
            if (impl_->permanentlyFailed) {
                if (outHr) {
                    *outHr = impl_->lastHr;
                }
                return nullptr;
            }
            if (impl_->inFlight.load(std::memory_order_acquire)) {
                std::wstring keyCopy = impl_->inFlightKey;
                lock.unlock();
                bool stillInFlight = false;
                if (auto ready = impl_->WaitForInFlight(
                        syncOnMiss, compilerKeep, keyCopy, outJustMaterialized, outHr, stillInFlight)) {
                    return ready;
                }
                return nullptr;
            }
            impl_->inFlight.store(true, std::memory_order_release);
            impl_->inFlightKey = cacheKey;
        }
        struct AsyncFlagRollback {
            LazyComputePsoHandle::Impl* impl = nullptr;
            bool armed = true;
            ~AsyncFlagRollback()
            {
                if (armed && impl) {
                    impl->CancelInFlight();
                }
            }
        } asyncRollback{impl_.get(), true};
        const PsoCompilePriority submitPriority =
            syncOnMiss && (StrictComputePsoDemand() ||
                RemainingBucketBudgetUs(PsoBudgetBucket::ComputeCompile) > 0ull)
                ? PsoCompilePriority::High : PsoCompilePriority::Normal;
        const bool isHeavyCompute =
            (entry->recordSize > kLargePrewarmRecordBytes) ||
            ((entry->featureMask & kFeatBvhEmptyBranch) != 0u);
        HeavyComputeSubmitScope heavyScope(isHeavyCompute);
        // entryMutex is unlocked across SubmitWithPriority so inline load(*library) hits can
        // safely call PublishResult without self-deadlocking. Strict demanded
        // compute waits have a deadline independent of the frame budget.
        const HRESULT subHr = compilerKeep->SubmitWithPriority(
            std::move(submitKey),
            [lib, translatedRoot, dxil, fromLibFlag, fromDedupFlag](
                TranslatedPipelineLibrary& l, const wchar_t* name,
                ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                // Resolve already probed this library before submitting the job.
                if (&l == lib.get()) {
                    return S_FALSE;
                }
                D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
                d.pRootSignature = translatedRoot.Get();
                d.CS = {dxil->data(), dxil->size()};
                bool dedup = false;
                const HRESULT hr = l.TryLoadCompute(name, d, IID_PPV_ARGS(outPso.GetAddressOf()), &dedup);
                if (SUCCEEDED(hr) && outPso) {
                    fromLibFlag->store(true, std::memory_order_relaxed);
                    fromDedupFlag->store(dedup, std::memory_order_relaxed);
                }
                return hr;
            },
            [deviceKeep, translatedRoot, dxil, compileRanFlag](ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                compileRanFlag->store(true, std::memory_order_relaxed);
                D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
                d.pRootSignature = translatedRoot.Get();
                d.CS = {dxil->data(), dxil->size()};
                return deviceKeep->CreateComputePipelineState(&d, IID_PPV_ARGS(outPso.GetAddressOf()));
            },
            [weakSelf, translatedRoot, plan, packPtr, lib, descFingerprint, fromLibFlag, fromDedupFlag,
             compileRanFlag, allowDiskStaticSamplers, keyCopy = std::move(completionKey)](
                HRESULT hr, ComPtr<ID3D12PipelineState> built) {
                if (hr == HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS) || hr == E_ABORT) {
                    if (auto strong = weakSelf.lock()) {
                        strong->impl_->CancelInFlight();
                    }
                    return;
                }
                const bool fromCache = fromLibFlag->load(std::memory_order_relaxed);
                const bool fromDedup = fromDedupFlag->load(std::memory_order_relaxed);
                const bool compileRan = compileRanFlag->load(std::memory_order_relaxed);
                if (SUCCEEDED(hr) && built) {
                    if (!fromCache && !compileRan &&
                        IsStaticSamplerPipelineKey(keyCopy) && !allowDiskStaticSamplers) {
                        if (auto strong = weakSelf.lock()) {
                            strong->impl_->CancelInFlight();
                        }
                        return;
                    }
                    ComPtr<ID3D12PipelineState> builtForCache;
                    if (lib && !fromCache) {
                        builtForCache = built;
                    }
                    bool published = false;
                    if (auto strong = weakSelf.lock()) {
                        auto mat = std::make_shared<MaterializedComputePso>();
                        mat->pipeline = std::move(built);
                        mat->rootSignature = translatedRoot;
                        mat->plan = plan;
                        mat->loadedFromCache = fromCache;
                        mat->loadedFromDedup = fromDedup;
                        published = strong->impl_->PublishResult(std::move(mat), S_OK);
                    }
                    if (builtForCache) {
                        (void)lib->StorePipelineWithFingerprint(
                            keyCopy.c_str(), builtForCache.Get(), descFingerprint);
                    }
                    if (published) {
                        packPtr->NoteExternalComputePsoResult(true, fromCache);
                        packPtr->NoteLazyMaterialized(fromCache, fromDedup);
                        if (lib) {
                            lib->NoteLazyMaterialized(fromCache, fromDedup);
                        }
                    }
                } else {
                    bool published = false;
                    if (auto strong = weakSelf.lock()) {
                        published = strong->impl_->PublishResult(nullptr, FAILED(hr) ? hr : E_FAIL);
                    }
                    if (published) {
                        packPtr->NoteExternalComputePsoResult(false, false);
                    }
                }
            },
            submitPriority, /*waitTimeoutMs=*/0u);
        if (FAILED(subHr)) {
            impl_->CancelInFlight();
            asyncRollback.armed = false;
            std::unique_lock<std::mutex> lock(impl_->entryMutex);
            if (impl_->materialized.load(std::memory_order_relaxed)) {
                if (outJustMaterialized && !impl_->claimed.exchange(true, std::memory_order_acq_rel)) {
                    *outJustMaterialized = true;
                }
                return impl_->result;
            }
            if (outHr) {
                *outHr = subHr;
            }
            return nullptr;
        }
        asyncRollback.armed = false;
        if (subHr == S_OK) {
            std::unique_lock<std::mutex> lock(impl_->entryMutex);
            if (impl_->materialized.load(std::memory_order_relaxed)) {
                if (outJustMaterialized && !impl_->claimed.exchange(true, std::memory_order_acq_rel)) {
                    *outJustMaterialized = true;
                }
                return impl_->result;
            }
            if (impl_->permanentlyFailed) {
                if (outHr) {
                    *outHr = impl_->lastHr;
                }
                return nullptr;
            }
        }
        bool stillInFlight = false;
        return impl_->WaitForInFlight(
            syncOnMiss, compilerKeep, cacheKey, outJustMaterialized, outHr, stillInFlight);
    }

    // Direct inline fallback when no AsyncPsoCompiler is attached.
    ComPtr<ID3D12PipelineState> builtPso;
    HRESULT buildHr = E_FAIL;
    bool loadedFromCache = false;
    bool loadedFromDedup = false;
    const auto directStart = Clock::now();
    if (compilerKeep) {
        const HRESULT subHr = compilerKeep->Submit(
            std::wstring(cacheKey),
            [&lib, translatedRoot, dxil, &loadedFromCache, &loadedFromDedup](
                TranslatedPipelineLibrary& l, const wchar_t* name,
                ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                if (&l == lib.get()) {
                    return S_FALSE;
                }
                D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
                d.pRootSignature = translatedRoot.Get();
                d.CS = {dxil->data(), dxil->size()};
                bool dedup = false;
                const HRESULT hr = l.TryLoadCompute(name, d, IID_PPV_ARGS(outPso.GetAddressOf()), &dedup);
                if (SUCCEEDED(hr) && outPso) {
                    loadedFromCache = true;
                    loadedFromDedup = dedup;
                }
                return hr;
            },
            [deviceKeep, translatedRoot, dxil](ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
                d.pRootSignature = translatedRoot.Get();
                d.CS = {dxil->data(), dxil->size()};
                return deviceKeep->CreateComputePipelineState(&d, IID_PPV_ARGS(outPso.GetAddressOf()));
            },
            [&buildHr, &builtPso](HRESULT hr, ComPtr<ID3D12PipelineState> pso) {
                buildHr = hr;
                builtPso = std::move(pso);
            },
            /*sync=*/true, /*highPriority=*/true);
        if (FAILED(subHr)) {
            buildHr = subHr;
        }
    } else {
        buildHr = deviceKeep->CreateComputePipelineState(&nativeDesc, IID_PPV_ARGS(builtPso.GetAddressOf()));
    }
    ConsumeFrameComputeCompileBudgetUs(ElapsedUs(directStart));

    if (FAILED(buildHr) || !builtPso) {
        const HRESULT failHr = FAILED(buildHr) ? buildHr : E_FAIL;
        bool firstFail = false;
        {
            std::unique_lock<std::mutex> lock(impl_->entryMutex);
            if (impl_->materialized.load(std::memory_order_relaxed)) {
                if (outJustMaterialized && !impl_->claimed.exchange(true, std::memory_order_acq_rel)) {
                    *outJustMaterialized = true;
                }
                return impl_->result;
            }
            if (!impl_->permanentlyFailed) {
                impl_->permanentlyFailed = true;
                impl_->lastHr = failHr;
                impl_->desc = {};
                firstFail = true;
            }
            if (outHr) {
                *outHr = impl_->lastHr;
            }
        }
        if (firstFail) {
            impl_->readyCv.notify_all();
            pack.NoteExternalComputePsoResult(false, false);
        }
        return nullptr;
    }

    if (lib && !loadedFromCache) {
        (void)lib->StorePipelineWithFingerprint(cacheKey.c_str(), builtPso.Get(), descFingerprint);
    }
    auto mat = std::make_shared<MaterializedComputePso>();
    mat->pipeline = std::move(builtPso);
    mat->rootSignature = std::move(translatedRoot);
    mat->plan = std::move(plan);
    mat->loadedFromCache = loadedFromCache;
    mat->loadedFromDedup = loadedFromDedup;
    std::shared_ptr<const MaterializedComputePso> publishedMat;
    bool didPublish = false;
    {
        std::unique_lock<std::mutex> lock(impl_->entryMutex);
        if (impl_->materialized.load(std::memory_order_relaxed)) {
            publishedMat = impl_->result;
            if (outJustMaterialized && !impl_->claimed.exchange(true, std::memory_order_acq_rel)) {
                *outJustMaterialized = true;
            }
        } else {
            impl_->result = mat;
            impl_->lastHr = S_OK;
            impl_->materialized.store(true, std::memory_order_release);
            impl_->claimed.store(true, std::memory_order_release);
            impl_->desc = {};
            publishedMat = std::move(mat);
            didPublish = true;
            if (outJustMaterialized) {
                *outJustMaterialized = true;
            }
        }
    }
    if (didPublish) {
        impl_->readyCv.notify_all();
        pack.NoteExternalComputePsoResult(true, loadedFromCache);
        pack.NoteLazyMaterialized(loadedFromCache, loadedFromDedup);
        if (lib) {
            lib->NoteLazyMaterialized(loadedFromCache, loadedFromDedup);
        }
    }
    return publishedMat;
}
catch (const std::bad_alloc&) {
    if (outHr) {
        *outHr = E_OUTOFMEMORY;
    }
    return nullptr;
}
catch (...) {
    if (outHr) {
        *outHr = E_FAIL;
    }
    return nullptr;
}

struct LazyComputePsoRegistry::Impl {
    struct DeviceEntryKey {
        ID3D12Device* device = nullptr;
        const PackIndexEntry* entry = nullptr;
        bool operator==(const DeviceEntryKey& other) const noexcept = default;
    };

    struct DeviceEntryKeyHash {
        size_t operator()(const DeviceEntryKey& k) const noexcept
        {
            uint64_t h = 14695981039346656037ull;
            const uintptr_t d = reinterpret_cast<uintptr_t>(k.device);
            const uintptr_t e = reinterpret_cast<uintptr_t>(k.entry);
            h = detail::Fnv1a64Update(h, &d, sizeof(d));
            h = detail::Fnv1a64Update(h, &e, sizeof(e));
            return static_cast<size_t>(h);
        }
    };

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    struct alignas(64) Shard {
        mutable std::mutex mutex;
        std::unordered_map<const void*, std::shared_ptr<LazyComputePsoHandle>> handles;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    std::array<Shard, 64> shards;
    std::mutex dedupMutex;
    std::unordered_map<DeviceEntryKey, std::weak_ptr<LazyComputePsoHandle>, DeviceEntryKeyHash> handlesByEntry;
    std::atomic<size_t> pendingCount{0u};

    static size_t ShardIndex(const void* key) noexcept
    {
        uintptr_t v = reinterpret_cast<uintptr_t>(key);
        v ^= v >> 16u;
        v *= 0x9e3779b97f4a7c15ull;
        v ^= v >> 32u;
        return static_cast<size_t>(v) & 63u;
    }
};

LazyComputePsoRegistry::LazyComputePsoRegistry()
    : impl_(std::make_unique<Impl>())
{
}

LazyComputePsoRegistry::~LazyComputePsoRegistry() = default;

LazyComputePsoRegistry& LazyComputePsoRegistry::Global() noexcept
{
    static LazyComputePsoRegistry s_global;
    return s_global;
}

bool LazyComputePsoRegistry::RegisterLazy(const void* titlePsoKey, LazyComputeDescriptor desc) noexcept
try
{
    if (!titlePsoKey || !desc.entry || !desc.device) {
        return false;
    }
    const PackCache& pack = desc.pack ? *desc.pack : PackCache::DefaultInstance();
    auto lib = desc.library;
    const Impl::DeviceEntryKey entryKey{desc.device.Get(), desc.entry};
    std::shared_ptr<LazyComputePsoHandle> handle;
    bool createdNewHandle = false;
    {
        const std::lock_guard dedupLock(impl_->dedupMutex);
        const auto it = impl_->handlesByEntry.find(entryKey);
        if (it != impl_->handlesByEntry.end()) {
            handle = it->second.lock();
        }
        if (!handle) {
            handle = std::make_shared<LazyComputePsoHandle>(std::move(desc));
            impl_->handlesByEntry.insert_or_assign(entryKey, handle);
            createdNewHandle = true;
        }
    }
    auto& shard = impl_->shards[Impl::ShardIndex(titlePsoKey)];
    bool insertedNew = false;
    {
        const std::lock_guard lock(shard.mutex);
        const auto [it, inserted] = shard.handles.insert_or_assign(titlePsoKey, handle);
        (void)it;
        insertedNew = inserted;
    }
    if (insertedNew) {
        impl_->pendingCount.fetch_add(1u, std::memory_order_relaxed);
    }
    pack.NoteLazyRegistered();
    if (lib) {
        lib->NoteLazyRegistered();
    }
    // Automatically enqueue low-priority background prewarming on all AsyncPsoCompiler
    // workers during boot/UI (zero disk I/O on the calling thread; deduplicated per
    // (device, entry) and opt-out via PC_COMPAT_D3D12_PREWARM_COMPUTE=0).
    if (createdNewHandle && PrewarmComputePsoEnabled()) {
        (void)handle->EnqueueBackgroundPrewarm();
    }
    return true;
}
catch (...) {
    return false;
}

void LazyComputePsoRegistry::PromotePrewarmOnBind(const void* titlePsoKey) noexcept
{
    if (!titlePsoKey || !PrewarmComputePsoEnabled()) return;
    std::shared_ptr<LazyComputePsoHandle> handle;
    {
        auto& shard = impl_->shards[Impl::ShardIndex(titlePsoKey)];
        const std::lock_guard lock(shard.mutex);
        const auto it = shard.handles.find(titlePsoKey);
        if (it != shard.handles.end()) handle = it->second;
    }
    if (handle) handle->PromotePrewarmOnBind();
}

std::shared_ptr<const MaterializedComputePso> LazyComputePsoRegistry::ResolveOnBind(
    const void* titlePsoKey,
    bool syncOnMiss,
    bool* outJustMaterialized,
    HRESULT* outHr,
    bool unregisterOnResolve) noexcept
{
    if (outJustMaterialized) {
        *outJustMaterialized = false;
    }
    if (outHr) {
        *outHr = S_FALSE;
    }
    if (!titlePsoKey) {
        return nullptr;
    }
    std::shared_ptr<LazyComputePsoHandle> handle;
    {
        auto& shard = impl_->shards[Impl::ShardIndex(titlePsoKey)];
        const std::lock_guard lock(shard.mutex);
        const auto it = shard.handles.find(titlePsoKey);
        if (it == shard.handles.end()) {
            return nullptr;
        }
        handle = it->second;
    }
    if (!handle) {
        return nullptr;
    }
    bool justMat = false;
    auto resolved = handle->Resolve(syncOnMiss, &justMat, outHr);
    if (outJustMaterialized) {
        *outJustMaterialized = justMat;
    }
    if (resolved && unregisterOnResolve) {
        Unregister(titlePsoKey);
    }
    return resolved;
}

void LazyComputePsoRegistry::Unregister(const void* titlePsoKey) noexcept
{
    if (!titlePsoKey) {
        return;
    }
    auto& shard = impl_->shards[Impl::ShardIndex(titlePsoKey)];
    bool erased = false;
    {
        const std::lock_guard lock(shard.mutex);
        erased = shard.handles.erase(titlePsoKey) > 0u;
    }
    if (erased) {
        impl_->pendingCount.fetch_sub(1u, std::memory_order_relaxed);
    }
}

void LazyComputePsoRegistry::ClearForDevice(ID3D12Device* device) noexcept
{
    if (!device) {
        return;
    }
    {
        const std::lock_guard dedupLock(impl_->dedupMutex);
        for (auto it = impl_->handlesByEntry.begin(); it != impl_->handlesByEntry.end();) {
            if (it->first.device == device || it->second.expired()) {
                it = impl_->handlesByEntry.erase(it);
            } else {
                ++it;
            }
        }
    }
    size_t removed = 0u;
    for (auto& shard : impl_->shards) {
        const std::lock_guard lock(shard.mutex);
        for (auto it = shard.handles.begin(); it != shard.handles.end();) {
            if (!it->second || it->second->Device() == device) {
                it = shard.handles.erase(it);
                ++removed;
            } else {
                ++it;
            }
        }
    }
    if (removed > 0u) {
        impl_->pendingCount.fetch_sub(removed, std::memory_order_relaxed);
    }
}

void LazyComputePsoRegistry::Clear() noexcept
{
    {
        const std::lock_guard dedupLock(impl_->dedupMutex);
        impl_->handlesByEntry.clear();
    }
    for (auto& shard : impl_->shards) {
        const std::lock_guard lock(shard.mutex);
        shard.handles.clear();
    }
    impl_->pendingCount.store(0u, std::memory_order_relaxed);
}

size_t LazyComputePsoRegistry::PendingCount() const noexcept
{
    return impl_->pendingCount.load(std::memory_order_relaxed);
}

} // namespace pc_compat::translated_shader_cache
