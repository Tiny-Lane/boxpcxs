#include "translated_pipeline_library.h"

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
constexpr uint32_t kDefaultFramePsoWaitBudgetMs = 1500u;
constexpr uint32_t kScreenPassPsoWaitBudgetMs = 10000u;
constexpr uint32_t kDefaultFrameComputePsoBudgetMs = 4000u;
constexpr uint32_t kMaxFramePsoWaitBudgetMs = 30000u;
constexpr ULONGLONG kFallbackBudgetWindowMs = 8000ull;
constexpr uint32_t kFallbackWindowMaxGrantMs = 4000u;
constexpr uint32_t kMaxFallbackRefreshesWithoutPresent = 2u;
constexpr size_t kMaxWarmGfxPairs = 8192u;
constexpr size_t kMaxWarmGfxFileBytes = 2u * 1024u * 1024u;
constexpr std::wstring_view kStaticSamplerKeySuffix = L"_ss";

enum class PsoBudgetBucket : uint8_t {
    NormalGraphics = 0u,
    ScreenPassGraphics = 1u,
    ComputeCompile = 2u,
};

std::mutex g_budgetWindowMutex;
std::atomic<uint64_t> g_framePsoWaitSpentUs{0ull};
std::atomic<uint64_t> g_screenPassPsoWaitSpentUs{0ull};
std::atomic<uint64_t> g_frameComputeCompileSpentUs{0ull};
std::atomic<uint64_t> g_fallbackWindowSpentUs{0ull};
std::atomic<ULONGLONG> g_framePsoWaitLastResetMs{0ull};
std::atomic<uint64_t> g_framePsoWaitGeneration{1ull};
std::atomic<bool> g_fallbackWindowActive{false};
std::atomic<uint32_t> g_fallbackRefreshesSincePresent{0u};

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

// On NVIDIA D3D12, static samplers live in a driver-owned per-process table whose
// indices are baked into serialized ID3D12PipelineLibrary1 blobs. With lazy
// multi-threaded root signature creation, cross-process .psolib loads bind wrong
// static samplers (wrong filter/address/comparison/LOD). Keep static-sampler PSOs
// in the same-process in-memory dedup map only, bypassing disk .psolib by default.
// Set PC_COMPAT_D3D12_PSOLIB_STATIC_SAMPLERS=1 to opt back into disk caching.
bool AllowDiskLibraryForStaticSamplers() noexcept
{
    static const bool allow = []() noexcept {
        wchar_t buf[16]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_PSOLIB_STATIC_SAMPLERS", buf, static_cast<DWORD>(std::size(buf)));
        return len == 1u && buf[0] == L'1';
    }();
    return allow;
}

void AppendStaticSamplerRootScopedSuffix(std::wstring& key, const ID3D12RootSignature* root)
{
    if (root && !AllowDiskLibraryForStaticSamplers()) {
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

void RefreshFallbackPsoWaitBudgetWindow() noexcept
{
    const ULONGLONG nowMs = GetTickCount64();
    ULONGLONG lastReset = g_framePsoWaitLastResetMs.load(std::memory_order_acquire);
    if (lastReset != 0ull && (nowMs < lastReset || (nowMs - lastReset) < kFallbackBudgetWindowMs)) {
        return;
    }
    const std::lock_guard lock(g_budgetWindowMutex);
    lastReset = g_framePsoWaitLastResetMs.load(std::memory_order_acquire);
    if (lastReset == 0ull) {
        g_framePsoWaitLastResetMs.store(nowMs, std::memory_order_release);
        return;
    }
    if (nowMs >= lastReset && (nowMs - lastReset) >= kFallbackBudgetWindowMs) {
        const uint32_t refreshes = g_fallbackRefreshesSincePresent.load(std::memory_order_relaxed);
        if (refreshes >= kMaxFallbackRefreshesWithoutPresent) {
            return;
        }
        g_fallbackRefreshesSincePresent.store(refreshes + 1u, std::memory_order_relaxed);
        g_fallbackWindowActive.store(true, std::memory_order_release);
        g_framePsoWaitSpentUs.store(0ull, std::memory_order_relaxed);
        g_screenPassPsoWaitSpentUs.store(0ull, std::memory_order_relaxed);
        g_frameComputeCompileSpentUs.store(0ull, std::memory_order_relaxed);
        g_fallbackWindowSpentUs.store(0ull, std::memory_order_relaxed);
        g_framePsoWaitGeneration.fetch_add(1ull, std::memory_order_release);
        g_framePsoWaitLastResetMs.store(nowMs, std::memory_order_release);
    }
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

std::atomic<uint64_t>& BucketSpentAtomic(PsoBudgetBucket bucket) noexcept
{
    switch (bucket) {
    case PsoBudgetBucket::ScreenPassGraphics:
        return g_screenPassPsoWaitSpentUs;
    case PsoBudgetBucket::ComputeCompile:
        return g_frameComputeCompileSpentUs;
    case PsoBudgetBucket::NormalGraphics:
    default:
        return g_framePsoWaitSpentUs;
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

uint64_t AtomicReserveFromCap(
    std::atomic<uint64_t>& spent, uint64_t capUs, uint64_t maxWantUs) noexcept
{
    if (capUs == 0ull || maxWantUs == 0ull) {
        return 0ull;
    }
    uint64_t cur = spent.load(std::memory_order_relaxed);
    for (;;) {
        if (cur >= capUs) {
            return 0ull;
        }
        const uint64_t grant = (std::min)(capUs - cur, maxWantUs);
        if (spent.compare_exchange_weak(
                cur, cur + grant, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return grant;
        }
    }
}

void AtomicSubtractClamped(std::atomic<uint64_t>& spent, uint64_t amount) noexcept
{
    if (amount == 0ull) {
        return;
    }
    uint64_t cur = spent.load(std::memory_order_relaxed);
    for (;;) {
        const uint64_t next = (cur > amount) ? (cur - amount) : 0ull;
        if (spent.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
    }
}

uint64_t RemainingBucketBudgetUs(PsoBudgetBucket bucket) noexcept
{
    RefreshFallbackPsoWaitBudgetWindow();
    uint64_t capUs = EffectiveBucketCapUs(bucket);
    if (capUs == 0ull) {
        return 0ull;
    }
    const bool inFallback = g_fallbackWindowActive.load(std::memory_order_acquire);
    const uint64_t fallbackCapUs = static_cast<uint64_t>(kFallbackWindowMaxGrantMs) * 1000ull;
    if (inFallback) {
        capUs = (std::min)(capUs, fallbackCapUs);
    }
    const uint64_t spentUs = BucketSpentAtomic(bucket).load(std::memory_order_relaxed);
    uint64_t remUs = spentUs < capUs ? (capUs - spentUs) : 0ull;
    if (inFallback && remUs > 0ull) {
        const uint64_t fbSpent = g_fallbackWindowSpentUs.load(std::memory_order_relaxed);
        const uint64_t fbRem = fbSpent < fallbackCapUs ? (fallbackCapUs - fbSpent) : 0ull;
        remUs = (std::min)(remUs, fbRem);
    }
    return remUs;
}

uint64_t ReserveBucketBudgetUs(
    PsoBudgetBucket bucket, uint64_t maxWantUs, uint64_t& outGeneration) noexcept
{
    RefreshFallbackPsoWaitBudgetWindow();
    outGeneration = g_framePsoWaitGeneration.load(std::memory_order_acquire);
    uint64_t capUs = EffectiveBucketCapUs(bucket);
    if (capUs == 0ull || maxWantUs == 0ull) {
        return 0ull;
    }
    const bool inFallback = g_fallbackWindowActive.load(std::memory_order_acquire);
    const uint64_t fallbackCapUs = static_cast<uint64_t>(kFallbackWindowMaxGrantMs) * 1000ull;
    if (inFallback) {
        capUs = (std::min)(capUs, fallbackCapUs);
    }
    auto& spent = BucketSpentAtomic(bucket);
    uint64_t grant = AtomicReserveFromCap(spent, capUs, maxWantUs);
    if (inFallback && grant > 0ull) {
        const uint64_t fbGrant = AtomicReserveFromCap(g_fallbackWindowSpentUs, fallbackCapUs, grant);
        if (fbGrant < grant) {
            AtomicSubtractClamped(spent, grant - fbGrant);
            grant = fbGrant;
        }
    }
    return grant;
}

void RefundBucketBudgetUs(
    PsoBudgetBucket bucket, uint64_t generation, uint64_t unusedUs) noexcept
{
    if (unusedUs == 0ull ||
        g_framePsoWaitGeneration.load(std::memory_order_acquire) != generation) {
        return;
    }
    AtomicSubtractClamped(BucketSpentAtomic(bucket), unusedUs);
    if (g_fallbackWindowActive.load(std::memory_order_acquire)) {
        AtomicSubtractClamped(g_fallbackWindowSpentUs, unusedUs);
    }
}

uint64_t ReserveFramePsoWaitBudgetUs(
    bool screenPassPriority, uint64_t maxWantUs, uint64_t& outGeneration) noexcept
{
    return ReserveBucketBudgetUs(
        screenPassPriority ? PsoBudgetBucket::ScreenPassGraphics : PsoBudgetBucket::NormalGraphics,
        maxWantUs, outGeneration);
}

void RefundFramePsoWaitBudgetUs(
    bool screenPassPriority, uint64_t generation, uint64_t unusedUs) noexcept
{
    RefundBucketBudgetUs(
        screenPassPriority ? PsoBudgetBucket::ScreenPassGraphics : PsoBudgetBucket::NormalGraphics,
        generation, unusedUs);
}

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
        if (IsStaticSamplerPipelineKey(key) && !AllowDiskLibraryForStaticSamplers()) {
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
    if (IsStaticSamplerPipelineKey(std::wstring_view(name)) && !AllowDiskLibraryForStaticSamplers()) {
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

bool TranslatedPipelineLibrary::IsWarmGraphicsPair(
    const std::array<uint8_t, 32>& primarySha256,
    const std::array<uint8_t, 32>* psSha256,
    bool isMesh) const noexcept
try
{
    if (impl_->loadedWarmGfxPairs.empty()) {
        return false;
    }
    const std::string key = FormatWarmGraphicsPairKey(primarySha256, psSha256, isMesh);
    return !key.empty() && impl_->loadedWarmGfxPairs.contains(key);
}
catch (...) {
    return false;
}

size_t TranslatedPipelineLibrary::LoadedWarmGraphicsPairCount() const noexcept
{
    return impl_->loadedWarmGfxPairs.size();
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

bool PrewarmWarmGraphicsPsoEnabled() noexcept
{
    if (IsTestProcess()) {
        return ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PREWARM_WARM_GFX");
    }
    static const bool cached = ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PREWARM_WARM_GFX");
    return cached;
}

void NotifyPresentFrameEnd() noexcept
{
    const std::lock_guard lock(g_budgetWindowMutex);
    g_framePsoWaitSpentUs.store(0ull, std::memory_order_relaxed);
    g_screenPassPsoWaitSpentUs.store(0ull, std::memory_order_relaxed);
    g_frameComputeCompileSpentUs.store(0ull, std::memory_order_relaxed);
    g_fallbackWindowSpentUs.store(0ull, std::memory_order_relaxed);
    g_fallbackWindowActive.store(false, std::memory_order_release);
    g_fallbackRefreshesSincePresent.store(0u, std::memory_order_relaxed);
    g_framePsoWaitGeneration.fetch_add(1ull, std::memory_order_release);
    g_framePsoWaitLastResetMs.store(GetTickCount64(), std::memory_order_release);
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
    if (elapsedUs > 0ull) {
        auto& spent = screenPassPriority ? g_screenPassPsoWaitSpentUs : g_framePsoWaitSpentUs;
        spent.fetch_add(elapsedUs, std::memory_order_relaxed);
        if (g_fallbackWindowActive.load(std::memory_order_acquire)) {
            g_fallbackWindowSpentUs.fetch_add(elapsedUs, std::memory_order_relaxed);
        }
    }
}

uint64_t RemainingFrameComputeCompileBudgetUs() noexcept
{
    return RemainingBucketBudgetUs(PsoBudgetBucket::ComputeCompile);
}

void ConsumeFrameComputeCompileBudgetUs(uint64_t elapsedUs) noexcept
{
    if (elapsedUs > 0ull) {
        g_frameComputeCompileSpentUs.fetch_add(elapsedUs, std::memory_order_relaxed);
        if (g_fallbackWindowActive.load(std::memory_order_acquire)) {
            g_fallbackWindowSpentUs.fetch_add(elapsedUs, std::memory_order_relaxed);
        }
    }
}

struct AsyncPsoCompiler::Impl {
    struct Job;
    using Queue = std::list<std::shared_ptr<Job>>;
    struct Job {
        std::wstring key;
        CompileFn compile;
        std::vector<CompletionFn> completions;
        Queue::iterator position;
        bool queued = false;
        PsoCompilePriority priority = PsoCompilePriority::Normal;
        std::mutex doneMutex;
        std::condition_variable doneCv;
        bool finished = false;
        HRESULT resultHr = E_FAIL;
        Pipeline resultPso;
    };

    static constexpr uint64_t kStoppingBit = uint64_t{1} << 63u;
    static constexpr uint64_t kCountMask = kStoppingBit - 1ull;

    std::shared_ptr<TranslatedPipelineLibrary> library;
    std::mutex mutex;
    std::condition_variable workChanged;
    std::condition_variable lifecycleChanged;
    Queue highQueue;
    Queue normalQueue;
    Queue backgroundQueue;
    size_t activeHighWorkers = 0u;
    size_t activeNormalWorkers = 0u;
    size_t activeBackgroundWorkers = 0u;
    size_t maxBackgroundWorkers = 6u;
    size_t maxNonHighWorkers = 4u;
    size_t reservedNormalWorkers = 0u;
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
                    envWorkers = static_cast<unsigned>(std::clamp(parsed, 1ul, 12ul));
                }
            }
        }
        const unsigned count = workerCount ? workerCount :
            (envWorkers ? envWorkers : std::clamp(hw / 3u, 2u, 4u));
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
        const size_t desiredBg = (std::max)(static_cast<size_t>(2u), (maxNonHighWorkers * 2u) / 3u);
        maxBackgroundWorkers = (std::min)(desiredBg, maxNonHighWorkers);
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
        if (library && hr != E_ABORT) {
            library->RecordCompileMiss(ElapsedUs(start));
            if (pso) {
                library->StorePipeline(key.c_str(), pso.Get());
            }
        }
        return hr;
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
            {
                std::unique_lock lock(mutex);
                const auto canPickNormal = [&]() noexcept -> bool {
                    const size_t activeNonHigh = activeNormalWorkers + activeBackgroundWorkers;
                    return !normalQueue.empty() &&
                        (stopping || activeNonHigh < maxNonHighWorkers);
                };
                const auto canPickHigh = [&]() noexcept -> bool {
                    if (highQueue.empty()) {
                        return false;
                    }
                    if (stopping || normalQueue.empty() || reservedNormalWorkers == 0u) {
                        return true;
                    }
                    // When Normal graphics/mesh PSOs are waiting, cap High concurrency so a
                    // compute High-priority flood can never starve Normal graphics compiles.
                    const size_t maxHighWhileNormalWaiting = workers.size() - reservedNormalWorkers;
                    return activeHighWorkers < maxHighWhileNormalWaiting || !canPickNormal();
                };
                const auto canPickBg = [&]() noexcept -> bool {
                    const size_t activeNonHigh = activeNormalWorkers + activeBackgroundWorkers;
                    // Never start background prewarm while High or Normal work is queued.
                    return !stopping &&
                        highQueue.empty() &&
                        normalQueue.empty() &&
                        !backgroundQueue.empty() &&
                        activeBackgroundWorkers < maxBackgroundWorkers &&
                        activeNonHigh < maxNonHighWorkers;
                };
                workChanged.wait(lock, [&] {
                    return stopping || canPickHigh() || canPickNormal() || canPickBg();
                });
                Queue* queue = nullptr;
                if (canPickHigh()) {
                    queue = &highQueue;
                    ++activeHighWorkers;
                    isHighJob = true;
                } else if (canPickNormal()) {
                    queue = &normalQueue;
                    ++activeNormalWorkers;
                    isNormalJob = true;
                } else if (canPickBg()) {
                    queue = &backgroundQueue;
                    ++activeBackgroundWorkers;
                    isBackgroundJob = true;
                }
                if (!queue) {
                    if (stopping) {
                        return;
                    }
                    continue;
                }
                job = std::move(queue->front());
                queue->pop_front();
                job->queued = false;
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
                const size_t activeNonHigh = activeNormalWorkers + activeBackgroundWorkers;
                if (!highQueue.empty() || (!normalQueue.empty() && activeNonHigh < maxNonHighWorkers)) {
                    notifyAll = (highQueue.size() + normalQueue.size()) > 1u ||
                        (!highQueue.empty() && !normalQueue.empty());
                    notifyOne = !notifyAll;
                } else if (!stopping && highQueue.empty() && normalQueue.empty() &&
                           backgroundQueue.size() > 1u &&
                           activeBackgroundWorkers < maxBackgroundWorkers &&
                           activeNonHigh < maxNonHighWorkers) {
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
            const bool activeBurst = !highQueue.empty() || !normalQueue.empty();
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

    Queue& QueueForPriority(PsoCompilePriority p) noexcept
    {
        switch (p) {
        case PsoCompilePriority::High:
            return highQueue;
        case PsoCompilePriority::Normal:
            return normalQueue;
        case PsoCompilePriority::BackgroundPrewarm:
        default:
            return backgroundQueue;
        }
    }

    HRESULT SubmitInternal(std::wstring key, const LoadFn& load, CompileFn compile,
                           CompletionFn completion, bool sync, PsoCompilePriority priority,
                           uint32_t waitTimeoutMs)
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
                const auto existing = jobs.find(key);
                if (existing != jobs.end()) {
                    waitJob = existing->second;
                    if (waitJob->queued) {
                        notifyPromoted = PromoteTo(*waitJob, PsoCompilePriority::High, true);
                    }
                } else {
                    inlineJob = std::make_shared<Job>();
                    inlineJob->key = std::move(key);
                    inlineJob->queued = false;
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
            {
                const std::lock_guard lock(mutex);
                if (stopping) {
                    return HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
                }
                const auto existing = jobs.find(key);
                if (existing != jobs.end()) {
                    if (library) {
                        library->RecordInFlightCoalesced();
                    }
                    waitJob = existing->second;
                    waitJob->completions.push_back(
                        [once](HRESULT hr, Pipeline built) { once->Invoke(hr, std::move(built)); });
                    if (waitJob->queued &&
                        static_cast<uint8_t>(waitJob->priority) <= static_cast<uint8_t>(priority)) {
                        if (PromoteTo(*waitJob, priority, true)) {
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
                    const auto entry = jobs.emplace(job->key, job).first;
                    auto& targetQueue = QueueForPriority(priority);
                    try {
                        targetQueue.push_front(job);
                    } catch (...) {
                        jobs.erase(entry);
                        throw;
                    }
                    job->position = targetQueue.begin();
                    job->queued = true;
                    waitJob = std::move(job);
                    needNotifyAll = true;
                }
            }
            if (needNotifyAll) {
                workChanged.notify_all();
            }
            // Reserve shared per-frame wait budget in short slices so one waiting
            // recording thread never locks out concurrent threads by hoarding the
            // entire remaining frame budget while waiting on a single cold compile.
            const bool useSharedBudget = (ConfiguredFramePsoWaitBudgetMs() > 0u);
            const uint64_t totalRequestedUs = static_cast<uint64_t>(waitTimeoutMs) * 1000ull;
            const uint64_t kWaitSliceUs = isHighPriority ? 50000ull : 25000ull;
            uint64_t totalWaitedUs = 0ull;
            bool finished = false;
            HRESULT waitHr = E_FAIL;
            Pipeline waitPso;
            while (!finished && totalWaitedUs < totalRequestedUs) {
                const uint64_t wantUs = (std::min)(kWaitSliceUs, totalRequestedUs - totalWaitedUs);
                uint64_t budgetGen = 0ull;
                const uint64_t grantedUs = useSharedBudget
                    ? ReserveFramePsoWaitBudgetUs(isHighPriority, wantUs, budgetGen)
                    : wantUs;
                if (grantedUs == 0ull) {
                    break;
                }
                const auto waitStart = Clock::now();
                {
                    std::unique_lock doneLock(waitJob->doneMutex);
                    finished = waitJob->doneCv.wait_for(
                        doneLock, std::chrono::microseconds(grantedUs),
                        [&] { return waitJob->finished; });
                    if (finished) {
                        waitHr = waitJob->resultHr;
                        waitPso = waitJob->resultPso;
                    }
                }
                const uint64_t sliceWaitedUs = ElapsedUs(waitStart);
                if (finished) {
                    totalWaitedUs += sliceWaitedUs;
                    if (useSharedBudget && sliceWaitedUs < grantedUs) {
                        RefundFramePsoWaitBudgetUs(isHighPriority, budgetGen, grantedUs - sliceWaitedUs);
                    }
                } else {
                    totalWaitedUs += (std::max)(sliceWaitedUs, grantedUs);
                }
            }
            if (finished) {
                once->Invoke(waitHr, std::move(waitPso));
                return S_OK;
            }
            return S_FALSE;
        }
        bool notifyAll = false;
        bool notifyOne = false;
        {
            const std::lock_guard lock(mutex);
            if (stopping) {
                return HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
            }
            const auto existing = jobs.find(key);
            if (existing != jobs.end()) {
                if (library) {
                    library->RecordInFlightCoalesced();
                }
                if (completion) {
                    existing->second->completions.push_back(std::move(completion));
                }
                if (existing->second->queued &&
                    static_cast<uint8_t>(existing->second->priority) < static_cast<uint8_t>(priority)) {
                    notifyAll = PromoteTo(*existing->second, priority, isHighPriority);
                }
            } else {
                auto job = std::make_shared<Job>();
                job->key = std::move(key);
                job->compile = std::move(compile);
                if (completion) {
                    job->completions.push_back(std::move(completion));
                }
                job->priority = priority;
                const auto entry = jobs.emplace(job->key, job).first;
                auto& queue = QueueForPriority(priority);
                try {
                    queue.push_back(job);
                } catch (...) {
                    jobs.erase(entry);
                    throw;
                }
                job->position = std::prev(queue.end());
                job->queued = true;
                if (priority != PsoCompilePriority::BackgroundPrewarm) {
                    notifyAll = true;
                } else if (highQueue.empty() && normalQueue.empty() &&
                           activeBackgroundWorkers < maxBackgroundWorkers &&
                           (activeNormalWorkers + activeBackgroundWorkers) < maxNonHighWorkers) {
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
    // Returns true when the job moved to a strictly higher priority tier.
    bool PromoteTo(Job& job, PsoCompilePriority targetPriority, bool toFront)
    {
        const PsoCompilePriority oldPriority = job.priority;
        const bool increased = static_cast<uint8_t>(targetPriority) > static_cast<uint8_t>(oldPriority);
        Queue& source = QueueForPriority(job.priority);
        Queue& dest = QueueForPriority(targetPriority);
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
        job.priority = targetPriority;
        return increased;
    }

    bool PriorityPromote(const std::wstring& key)
    {
        bool increased = false;
        {
            const std::lock_guard lock(mutex);
            const auto job = jobs.find(key);
            if (job == jobs.end() || !job->second->queued) {
                return false;
            }
            increased = PromoteTo(*job->second, PsoCompilePriority::High, true);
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
            if (job == jobs.end() || !job->second->queued) {
                return false;
            }
            if (static_cast<uint8_t>(job->second->priority) >= static_cast<uint8_t>(minPriority)) {
                return false;
            }
            increased = PromoteTo(*job->second, minPriority, minPriority == PsoCompilePriority::High);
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
                while (!backgroundQueue.empty()) {
                    auto job = std::move(backgroundQueue.front());
                    backgroundQueue.pop_front();
                    job->queued = false;
                    jobs.erase(job->key);
                    std::vector<CompletionFn> comps;
                    comps.swap(job->completions);
                    cancelledBg.emplace_back(std::move(job), std::move(comps));
                }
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
    std::wstring key, const LoadFn& load, CompileFn compile, CompletionFn completion) noexcept
try
{
    return impl_->SubmitInternal(
        std::move(key), load, std::move(compile), std::move(completion),
        /*sync=*/false, PsoCompilePriority::BackgroundPrewarm, 0u);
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

bool AsyncPsoCompiler::PriorityPromote(const std::wstring& key) noexcept
try
{
    return impl_->PriorityPromote(key);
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
        if (compilerKeep && !keyCopy.empty()) {
            if (syncOnMiss) {
                (void)compilerKeep->PriorityPromote(keyCopy);
            } else {
                (void)compilerKeep->PriorityPromoteAtLeast(keyCopy, PsoCompilePriority::Normal);
            }
        }
        const PsoBudgetBucket bucket =
            syncOnMiss ? PsoBudgetBucket::ComputeCompile : PsoBudgetBucket::NormalGraphics;
        // Reserve shared per-frame compute/graphics budget in short slices so one waiting
        // recording thread never hoards the entire 4000ms budget and forces concurrent
        // subrender threads to skip into cPso.
        const uint64_t totalCapUs = EffectiveBucketCapUs(bucket);
        const uint64_t kWaitSliceUs = syncOnMiss ? 50000ull : 25000ull;
        uint64_t totalWaitedUs = 0ull;
        while (totalWaitedUs < totalCapUs) {
            if (materialized.load(std::memory_order_acquire) ||
                !inFlight.load(std::memory_order_acquire)) {
                break;
            }
            const uint64_t wantUs = (std::min)(kWaitSliceUs, totalCapUs - totalWaitedUs);
            uint64_t budgetGen = 0ull;
            const uint64_t grantedUs = ReserveBucketBudgetUs(bucket, wantUs, budgetGen);
            if (grantedUs == 0ull) {
                break;
            }
            const auto waitStart = Clock::now();
            bool done = false;
            {
                std::unique_lock<std::mutex> lock(entryMutex);
                done = readyCv.wait_for(
                    lock, std::chrono::microseconds(grantedUs), [&] {
                        return materialized.load(std::memory_order_relaxed) ||
                            permanentlyFailed ||
                            !inFlight.load(std::memory_order_relaxed);
                    });
            }
            const uint64_t sliceWaitedUs = ElapsedUs(waitStart);
            if (done) {
                totalWaitedUs += sliceWaitedUs;
                if (sliceWaitedUs < grantedUs) {
                    RefundBucketBudgetUs(bucket, budgetGen, grantedUs - sliceWaitedUs);
                }
                break;
            }
            totalWaitedUs += (std::max)(sliceWaitedUs, grantedUs);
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
            *outHr = S_FALSE;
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
    const HRESULT subHr = compilerKeep->SubmitBackground(
        std::move(submitKey),
        /*load=*/nullptr,
        [weakSelf, deviceKeep, entry, packPtr, lib, buildState,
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
                AppendStaticSamplerRootScopedSuffix(libKey, root.Get());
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
                    return S_OK;
                }
            }
            const HRESULT hr = deviceKeep->CreateComputePipelineState(
                &d, IID_PPV_ARGS(outPso.GetAddressOf()));
            if (SUCCEEDED(hr) && outPso) {
                if (lib) {
                    (void)lib->StorePipelineWithFingerprint(libKey.c_str(), outPso.Get(), fp);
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
        });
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
    if ((plan->featureMask & kFeatStaticSamplers) != 0u) {
        AppendStaticSamplerRootScopedSuffix(cacheKey, translatedRoot.Get());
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
            syncOnMiss ? PsoCompilePriority::High : PsoCompilePriority::Normal;
        // entryMutex is unlocked across SubmitWithPriority so inline load(*library) hits can
        // safely call PublishResult without self-deadlocking. Bounded waiting happens via
        // WaitForInFlight using the dedicated 4000ms compute compile budget when syncOnMiss=true.
        const HRESULT subHr = compilerKeep->SubmitWithPriority(
            std::move(submitKey),
            [translatedRoot, dxil, fromLibFlag, fromDedupFlag](
                TranslatedPipelineLibrary& l, const wchar_t* name,
                ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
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
             compileRanFlag, keyCopy = std::move(completionKey)](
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
                    if (!fromCache && !compileRan && IsStaticSamplerPipelineKey(keyCopy)) {
                        if (auto strong = weakSelf.lock()) {
                            strong->impl_->CancelInFlight();
                        }
                        return;
                    }
                    if (lib && !fromCache) {
                        (void)lib->StorePipelineWithFingerprint(keyCopy.c_str(), built.Get(), descFingerprint);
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
            [translatedRoot, dxil, &loadedFromCache, &loadedFromDedup](
                TranslatedPipelineLibrary& l, const wchar_t* name,
                ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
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

std::shared_ptr<const MaterializedComputePso> LazyComputePsoRegistry::ResolveOnBind(
    const void* titlePsoKey,
    bool syncOnMiss,
    bool* outJustMaterialized,
    HRESULT* outHr) noexcept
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
    if (resolved) {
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
