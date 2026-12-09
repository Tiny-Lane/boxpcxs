#include "translated_pipeline_library.h"
#include "translated_pso_internal.h"
#include "translated_root_signature_cache.h"
#include "pipeline_cache_file.h"
#include "../scarlett_pipeline_binding.h"
#include "../../common/pc_compat_config.h"
#include "../../common/win32_file_path.h"
#include "../../debug_trace.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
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

uint64_t ElapsedUs(Clock::time_point start) noexcept
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
}

bool ReadDefaultEnabledEnvBool(const wchar_t* name) noexcept
{
    return pc_compat::ReadEnvBoolFlag(name, true);
}

bool IsHostRamLimited() noexcept
{
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (!GlobalMemoryStatusEx(&memory)) {
        return false;
    }
    constexpr uint64_t kLimitedPhysBytes = 16ull * 1024ull * 1024ull * 1024ull;
    return memory.ullTotalPhys <= kLimitedPhysBytes;
}

} // namespace pso_internal

// Internal-only: synchronizes the runtime LRU threshold as a side effect.
// Callers in this file are TrimIdleState (sync before eviction hooks) and
// ColdTemplateIdleThresholdFrames (needs the synchronized value).
uint64_t ColdPsoLruIdleThresholdFrames() noexcept;

namespace {

using Microsoft::WRL::ComPtr;
using Clock = pso_internal::Clock;
using pso_internal::PipelineNameHash;
using pc_compat::translated_detail::ShouldBypassTranslatedEnvCache;

thread_local uint32_t t_inIdleTrimHookDepth = 0u;

std::atomic<uint64_t> g_psoLruClockMs{0ull};

constexpr uint64_t kDefaultColdPsoLruIdleMs = 20000ull;
constexpr uint64_t kMinColdPsoLruIdleMs = 1000ull;
constexpr uint64_t kMaxColdPsoLruIdleMs = 300000ull;
constexpr uint64_t kDefaultColdPsoLruIdleFrames = 30ull;
constexpr uint64_t kMinColdPsoLruIdleFrames = 1ull;
constexpr uint64_t kMaxColdPsoLruIdleFrames = 10000ull;
constexpr uint64_t kDefaultColdTemplateIdleFrames = 20ull;
constexpr size_t kDefaultColdPsoLruMinResident = 64u;
constexpr size_t kMaxColdPsoLruMinResident = 4096u;

uint64_t ReadClampedEnvU64(const wchar_t* name, uint64_t defaultVal, uint64_t minVal, uint64_t maxVal) noexcept
{
    wchar_t buf[32]{};
    const DWORD len = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0u || len >= std::size(buf)) {
        return defaultVal;
    }
    wchar_t* end = nullptr;
    const unsigned long long parsed = std::wcstoull(buf, &end, 10);
    if (end == buf) {
        return defaultVal;
    }
    return (std::min)((std::max)(static_cast<uint64_t>(parsed), minVal), maxVal);
}

[[nodiscard]] StablePipelineAdapterIdentity QueryStablePipelineAdapterIdentity(
    const LUID& luid) noexcept
{
    using Microsoft::WRL::ComPtr;
    using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
    StablePipelineAdapterIdentity identity{};
    HMODULE module = GetModuleHandleW(L"dxgi.dll");
    const bool loadedHere = (module == nullptr);
    if (loadedHere) {
        module = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (!module) {
        return identity;
    }
    {
        const auto create = reinterpret_cast<CreateFactoryFn>(
            GetProcAddress(module, "CreateDXGIFactory1"));
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter1> adapter;
        if (create &&
            SUCCEEDED(create(IID_PPV_ARGS(factory.GetAddressOf()))) && factory &&
            SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(adapter.GetAddressOf()))) &&
            adapter) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                identity.vendorId = desc.VendorId;
                identity.deviceId = desc.DeviceId;
                identity.subSysId = desc.SubSysId;
                identity.revision = desc.Revision;
                // Zero PCI ids or an empty description do not identify a
                // reboot-stable adapter for the disk cache filename.
                identity.hasHardwareIds = desc.VendorId != 0u &&
                    desc.DeviceId != 0u && desc.Description[0] != L'\0';
            }
            LARGE_INTEGER version{};
            if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &version))) {
                identity.driverVersion = static_cast<uint64_t>(version.QuadPart);
            }
        }
    }
    if (loadedHere) {
        FreeLibrary(module);
    }
    return identity;
}

constexpr size_t kMaxComputeHistoryEntries = 8192u;
constexpr size_t kMaxComputeHistoryFileBytes = 2u * 1024u * 1024u;
constexpr size_t kMaxActiveDedupPerShard = 16u;
static_assert(kMaxActiveDedupPerShard > 0u);

bool IsPsoExclusivelyOwned(ID3D12PipelineState* pso) noexcept
{
    if (!pso) {
        return false;
    }
    const ULONG refs = pso->AddRef();
    pso->Release();
    return refs == 2u;
}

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
// process-local static sampler table in canonical pack order at device startup,
// so cross-process .psolib reuse for static-sampler PSOs is safe on all verified
// adapters (including NVIDIA) unless explicitly disabled via
// PC_COMPAT_D3D12_STATIC_SAMPLER_DISK_CACHE=0.
bool IsStaticSamplerDiskCacheAllowedForVendor(uint32_t vendorId) noexcept
{
    if (vendorId == 0u) {
        return false;
    }
    const auto readEnv = []() noexcept {
        return pso_internal::ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_STATIC_SAMPLER_DISK_CACHE");
    };
    if (ShouldBypassTranslatedEnvCache()) {
        return readEnv();
    }
    static const bool allow = readEnv();
    return allow;
}

// Configurable read-only ID3D12PipelineLibrary1 shard count. Spreading loads
// across multiple read-only libraries created over the same mapped snapshot
// bytes avoids single-library driver mutex serialization during startup prewarm.
// Small snapshots (< 4 MiB) and very large snapshots (>= 256 MiB) stay
// single-shard by default to avoid multi-hundred-MiB driver library commit
// duplication, and idle shards / dormant primary libraries are released once
// startup loading subsides.
constexpr size_t kMinPayloadBytesForAutoShards = 4u * 1024u * 1024u;
constexpr size_t kLargePayloadBytesForSingleShard = 256u * 1024u * 1024u;
constexpr uint64_t kReadOnlyShardIdleReleaseMs = 5000ull;
constexpr uint64_t kPrimaryLibraryIdleReleaseMs = 3000ull;

uint32_t ResolveConfiguredLibraryShardCount(size_t payloadBytes) noexcept
{
    struct ShardPolicy {
        uint32_t explicitOverride = 0u;
        uint32_t autoDefault = 1u;
    };
    auto compute = []() noexcept -> ShardPolicy {
        ShardPolicy policy{};
        std::wstring envBuf;
        if (pc_compat::ReadEnvString(L"PC_COMPAT_D3D12_PSOLIB_SHARDS", envBuf) && !envBuf.empty()) {
            wchar_t* end = nullptr;
            const unsigned long parsed = std::wcstoul(envBuf.c_str(), &end, 10);
            if (end && *end == L'\0' && parsed >= 1ul) {
                policy.explicitOverride = static_cast<uint32_t>(std::clamp(parsed, 1ul, 16ul));
                policy.autoDefault = policy.explicitOverride;
                return policy;
            }
        }
        const unsigned hw = std::thread::hardware_concurrency();
        if (pso_internal::IsHostRamLimited() || hw < 8u) {
            policy.autoDefault = 1u;
        } else {
            policy.autoDefault = (hw >= 16u) ? 4u : 2u;
        }
        return policy;
    };
    const ShardPolicy policy = ShouldBypassTranslatedEnvCache()
        ? compute()
        : [&]() noexcept -> const ShardPolicy& {
              static const ShardPolicy cached = compute();
              return cached;
          }();
    if (policy.explicitOverride != 0u) {
        return policy.explicitOverride;
    }
    if (payloadBytes < kMinPayloadBytesForAutoShards) {
        return 1u;
    }
    if (payloadBytes >= kLargePayloadBytesForSingleShard) {
        return 1u;
    }
    return policy.autoDefault;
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

HRESULT AcquirePipelineCacheWriter(const std::filesystem::path& directory, FileHandle& lease)
{
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) {
        return HRESULT_FROM_WIN32(error.value());
    }
    // The directory-level history files are shared by every adapter. A live
    // exclusive file handle grants one writer across processes and file aliases.
    // Delete-on-close also releases the lease when the process terminates.
    const auto lockPath = directory / L"pipeline_library.writer.lock";
    lease.value = CreateFileW(lockPath.c_str(), GENERIC_WRITE | DELETE, 0u,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    return lease.value == INVALID_HANDLE_VALUE ? LastErrorHr() : S_OK;
}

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

HRESULT OpenSnapshot(const std::filesystem::path& path, std::unique_ptr<MappedFile>& snapshot)
{
    auto mapped = std::make_unique<MappedFile>();
    // Keep this handle and the view alive together through every future rename.
    mapped->file.value = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (mapped->file.value == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            ? S_FALSE : HRESULT_FROM_WIN32(error);
    }
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(mapped->file.value, &length)) {
        return LastErrorHr();
    }
    if (length.QuadPart <= static_cast<LONGLONG>(sizeof(PipelineCacheHeader)) ||
        static_cast<uint64_t>(length.QuadPart) > (std::numeric_limits<size_t>::max)()) {
        return S_FALSE;
    }
    mapped->size = static_cast<size_t>(length.QuadPart);
    const HRESULT hr = mapped->Map(false);
    if (FAILED(hr)) {
        return hr;
    }
    snapshot = std::move(mapped);
    return S_OK;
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

uint64_t HashBytecode64(uint64_t h, const D3D12_SHADER_BYTECODE& bc) noexcept
{
    h = detail::Fnv1a64Update(h, &bc.BytecodeLength, sizeof(bc.BytecodeLength));
    if (bc.pShaderBytecode && bc.BytecodeLength > 0u) {
        h = detail::Fnv1a64Update(h, bc.pShaderBytecode, bc.BytecodeLength);
    }
    return h;
}

uint64_t HashBlendDesc64(uint64_t h, const D3D12_BLEND_DESC& blend) noexcept
{
    // Hash field-by-field so uninitialized trailing padding after
    // UINT8 RenderTargetWriteMask cannot cause false dedup misses.
    const auto feed = [&](const auto& field) noexcept {
        h = detail::Fnv1a64Update(h, &field, sizeof(field));
    };
    feed(blend.AlphaToCoverageEnable);
    feed(blend.IndependentBlendEnable);
    for (const auto& rt : blend.RenderTarget) {
        feed(rt.BlendEnable);
        feed(rt.LogicOpEnable);
        feed(rt.SrcBlend);
        feed(rt.DestBlend);
        feed(rt.BlendOp);
        feed(rt.SrcBlendAlpha);
        feed(rt.DestBlendAlpha);
        feed(rt.BlendOpAlpha);
        feed(rt.LogicOp);
        feed(rt.RenderTargetWriteMask);
    }
    return h;
}

uint64_t HashDepthStencilOp64(uint64_t h, const D3D12_DEPTH_STENCILOP_DESC& op) noexcept
{
    h = detail::Fnv1a64Update(h, &op.StencilFailOp, sizeof(op.StencilFailOp));
    h = detail::Fnv1a64Update(h, &op.StencilDepthFailOp, sizeof(op.StencilDepthFailOp));
    h = detail::Fnv1a64Update(h, &op.StencilPassOp, sizeof(op.StencilPassOp));
    h = detail::Fnv1a64Update(h, &op.StencilFunc, sizeof(op.StencilFunc));
    return h;
}

uint64_t HashDepthStencilCommon64(
    uint64_t h,
    BOOL depthEnable,
    D3D12_DEPTH_WRITE_MASK depthWriteMask,
    D3D12_COMPARISON_FUNC depthFunc,
    BOOL stencilEnable,
    UINT8 stencilReadMask,
    UINT8 stencilWriteMask,
    const D3D12_DEPTH_STENCILOP_DESC& frontFace,
    const D3D12_DEPTH_STENCILOP_DESC& backFace) noexcept
{
    // Field-by-field hashing skips the 2-byte struct padding after StencilWriteMask.
    h = detail::Fnv1a64Update(h, &depthEnable, sizeof(depthEnable));
    h = detail::Fnv1a64Update(h, &depthWriteMask, sizeof(depthWriteMask));
    h = detail::Fnv1a64Update(h, &depthFunc, sizeof(depthFunc));
    h = detail::Fnv1a64Update(h, &stencilEnable, sizeof(stencilEnable));
    h = detail::Fnv1a64Update(h, &stencilReadMask, sizeof(stencilReadMask));
    h = detail::Fnv1a64Update(h, &stencilWriteMask, sizeof(stencilWriteMask));
    h = HashDepthStencilOp64(h, frontFace);
    h = HashDepthStencilOp64(h, backFace);
    return h;
}

uint64_t HashStreamOutput64(uint64_t h, const D3D12_STREAM_OUTPUT_DESC& so) noexcept
{
    h = detail::Fnv1a64Update(h, &so.NumEntries, sizeof(so.NumEntries));
    for (UINT i = 0u; i < so.NumEntries && so.pSODeclaration; ++i) {
        const auto& e = so.pSODeclaration[i];
        h = detail::Fnv1a64Update(h, &e.Stream, sizeof(e.Stream));
        if (e.SemanticName) {
            h = detail::Fnv1a64Update(h, e.SemanticName, std::strlen(e.SemanticName));
        }
        h = detail::Fnv1a64Update(h, &e.SemanticIndex, sizeof(e.SemanticIndex));
        h = detail::Fnv1a64Update(h, &e.StartComponent, sizeof(e.StartComponent));
        h = detail::Fnv1a64Update(h, &e.ComponentCount, sizeof(e.ComponentCount));
        h = detail::Fnv1a64Update(h, &e.OutputSlot, sizeof(e.OutputSlot));
    }
    h = detail::Fnv1a64Update(h, &so.NumStrides, sizeof(so.NumStrides));
    if (so.pBufferStrides && so.NumStrides > 0u) {
        h = detail::Fnv1a64Update(h, so.pBufferStrides, sizeof(UINT) * so.NumStrides);
    }
    h = detail::Fnv1a64Update(h, &so.RasterizedStream, sizeof(so.RasterizedStream));
    return h;
}

uint64_t HashViewInstancing64(uint64_t h, const D3D12_VIEW_INSTANCING_DESC& vi) noexcept
{
    h = detail::Fnv1a64Update(h, &vi.ViewInstanceCount, sizeof(vi.ViewInstanceCount));
    h = detail::Fnv1a64Update(h, &vi.Flags, sizeof(vi.Flags));
    for (UINT i = 0u; i < vi.ViewInstanceCount && vi.pViewInstanceLocations; ++i) {
        const auto& loc = vi.pViewInstanceLocations[i];
        h = detail::Fnv1a64Update(h, &loc.ViewportArrayIndex, sizeof(loc.ViewportArrayIndex));
        h = detail::Fnv1a64Update(h, &loc.RenderTargetArrayIndex, sizeof(loc.RenderTargetArrayIndex));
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
        hash = detail::HashInputLayout64(hash, layout);
    } else if constexpr (std::is_same_v<T, D3D12_BLEND_DESC>) {
        D3D12_BLEND_DESC blend{};
        std::memcpy(&blend, payload, sizeof(blend));
        hash = HashBlendDesc64(hash, blend);
    } else if constexpr (std::is_same_v<T, D3D12_DEPTH_STENCIL_DESC>) {
        D3D12_DEPTH_STENCIL_DESC state{};
        std::memcpy(&state, payload, sizeof(state));
        hash = HashDepthStencilCommon64(
            hash, state.DepthEnable, state.DepthWriteMask, state.DepthFunc,
            state.StencilEnable, state.StencilReadMask, state.StencilWriteMask,
            state.FrontFace, state.BackFace);
    } else if constexpr (std::is_same_v<T, D3D12_DEPTH_STENCIL_DESC1>) {
        D3D12_DEPTH_STENCIL_DESC1 state{};
        std::memcpy(&state, payload, sizeof(state));
        hash = HashDepthStencilCommon64(
            hash, state.DepthEnable, state.DepthWriteMask, state.DepthFunc,
            state.StencilEnable, state.StencilReadMask, state.StencilWriteMask,
            state.FrontFace, state.BackFace);
        hash = detail::Fnv1a64Update(hash, &state.DepthBoundsTestEnable, sizeof(state.DepthBoundsTestEnable));
    } else if constexpr (std::is_same_v<T, D3D12_DEPTH_STENCIL_DESC2>) {
        D3D12_DEPTH_STENCIL_DESC2 state{};
        std::memcpy(&state, payload, sizeof(state));
        const auto hashField = [&](const auto& field) {
            hash = detail::Fnv1a64Update(hash, &field, sizeof(field));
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
    } else if constexpr (std::is_same_v<T, D3D12_STREAM_OUTPUT_DESC>) {
        D3D12_STREAM_OUTPUT_DESC so{};
        std::memcpy(&so, payload, sizeof(so));
        hash = HashStreamOutput64(hash, so);
    } else if constexpr (std::is_same_v<T, D3D12_CACHED_PIPELINE_STATE>) {
        D3D12_CACHED_PIPELINE_STATE cached{};
        std::memcpy(&cached, payload, sizeof(cached));
        hash = detail::Fnv1a64Update(hash, &cached.CachedBlobSizeInBytes, sizeof(cached.CachedBlobSizeInBytes));
        if (cached.pCachedBlob && cached.CachedBlobSizeInBytes > 0u) {
            hash = detail::Fnv1a64Update(hash, cached.pCachedBlob, cached.CachedBlobSizeInBytes);
        }
    } else if constexpr (std::is_same_v<T, D3D12_VIEW_INSTANCING_DESC>) {
        D3D12_VIEW_INSTANCING_DESC vi{};
        std::memcpy(&vi, payload, sizeof(vi));
        hash = HashViewInstancing64(hash, vi);
    } else {
        hash = detail::Fnv1a64Update(hash, payload, sizeof(T));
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

} // namespace

// Shared persisted usage book. Loading is immutable; observations are flushed
// independently of large driver-library snapshots, including during a compile stall.
struct WarmPipelineUsageBook {
    std::filesystem::path path;
    bool writable = false;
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
            static_cast<uint64_t>(length.QuadPart) > kMaxComputeHistoryFileBytes) {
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
        while (pos < content.size() && loaded.size() < kMaxComputeHistoryEntries) {
            const size_t eol = content.find('\n', pos);
            if (eol == std::string::npos) {
                // An interrupted append may have left an unterminated record.
                break;
            }
            size_t end = eol;
            while (end > pos && (content[end - 1u] == '\r' || content[end - 1u] == ' ' || content[end - 1u] == '\t')) {
                --end;
            }
            size_t start = pos;
            while (start < end && (content[start] == ' ' || content[start] == '\t')) {
                ++start;
            }
            std::array<uint8_t, 32> sha{};
            if (ParseHexSha256(std::string_view(content).substr(start, end - start), sha)) {
                auto key = ComputeUsageKey(sha);
                loaded.insert(key);
                observed.insert(std::move(key));
            }
            pos = eol + 1u;
        }
    }
    catch (...) {
    }

    HRESULT Save() noexcept
    try
    {
        const std::lock_guard saveLock(saveMutex);
        if (!writable) {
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
            if (observed.size() >= kMaxComputeHistoryEntries || !observed.emplace(key).second) {
                return;
            }
            ++generation;
        }
        if (!persistNow || !writable) {
            return;
        }
        const std::lock_guard saveLock(saveMutex);
        FileHandle file;
        file.value = CreateFileW(path.c_str(), FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file.value == INVALID_HANDLE_VALUE) {
            pc_compat::Trace("[pc_compat][translated-psolib] open compute history failed win32=%lu", GetLastError());
            return;
        }
        // Delimit the new digest from any partial tail left by an older
        // process. Only complete framed digests are admitted on the next load.
        const std::string record = '\n' + key + '\n';
        DWORD written = 0u;
        if (!WriteFile(file.value, record.data(), static_cast<DWORD>(record.size()), &written, nullptr) ||
            written != record.size()) {
            // The in-memory observation is still dirty for the atomic save.
            pc_compat::Trace("[pc_compat][translated-psolib] incomplete compute history append bytes=%lu", written);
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
        uint64_t lastUseSeq = 0ull;
        ComPtr<ID3D12PipelineState> pso;
    };

    struct alignas(64) LoadShard {
        std::mutex mutex;
        uint64_t useSeq = 0ull;
        std::unordered_map<std::wstring, CachedPsoEntry, PipelineNameHash, std::equal_to<>> activePsos;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    std::filesystem::path path;
    FileHandle writerLease;
    HRESULT writerStatus = S_FALSE;
    PipelineCacheHeader header;
    HRESULT status = E_INVALIDARG;
    bool staticSamplerDiskCacheAllowed = false;
    bool warmOnDisk = false;
    struct LazyReadOnlyShard {
        std::atomic<ID3D12PipelineLibrary1*> ptr{nullptr};
        std::atomic<bool> failed{false};
        ComPtr<ID3D12PipelineLibrary1> owner;
    };

    // Declaration order is safety-critical:
    // 1. device1 outlives snapshot and libraries (matching D3D12 child lifetime)
    //    so a dormant primary library can be transparently reopened on demand.
    // 2. D3D12 borrows the mapped snapshot memory for the lifetime of library
    //    and readOnlyShards, so snapshot MUST be declared before them so it is
    //    unmapped AFTER they are released.
    ComPtr<ID3D12Device1> device1;
    std::unique_ptr<MappedFile> snapshot;
    ComPtr<ID3D12PipelineLibrary1> library;
    std::unique_ptr<LazyReadOnlyShard[]> readOnlyShards;
    uint32_t configuredShardCount = 1u;
    std::mutex readOnlyShardInitMutex;
    std::atomic<uint32_t> activeLibraryLoads{0u};
    std::atomic<uint32_t> materializedShardCount{1u};
    std::atomic<uint64_t> lastReadOnlyShardUseMs{0ull};
    std::atomic<uint64_t> lastLibraryUseMs{0ull};
    std::atomic<bool> snapshotPublishedOnDisk{false};
    std::atomic<bool> primaryLibraryDormant{false};
    std::atomic<uint32_t> pendingStoreCount{0u};
    std::shared_mutex libraryMutex;
    std::array<LoadShard, 128> loadShards;
    std::unordered_set<std::wstring, PipelineNameHash, std::equal_to<>> names;
    std::mutex pendingStoresMutex;
    std::unordered_map<std::wstring, ComPtr<ID3D12PipelineState>, PipelineNameHash, std::equal_to<>> pendingStores;
    uint64_t generation = 0; // Protected by libraryMutex.
    std::mutex saveMutex;
    std::atomic<uint64_t> savedGeneration{0}; // Written under saveMutex or exclusive libraryMutex (fallback reset).
    Clock::time_point lastSaveAttempt = Clock::time_point::min();
    std::atomic<uint64_t> loadedCount{0};
    std::atomic<uint64_t> storedCount{0};
    std::atomic<uint64_t> pendingStoreFailureCount{0};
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
    std::mutex idleTrimHooksMutex;
    std::condition_variable idleTrimHooksCv;
    uint32_t activeIdleTrimCalls = 0u;
    std::vector<std::pair<const void*, IdleTrimHook>> idleTrimHooks;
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
        if (!device) {
            return;
        }
        status = device->QueryInterface(IID_PPV_ARGS(device1.GetAddressOf()));
        if (FAILED(status)) {
            return;
        }
        // Key both filename and PCPL v5 header on reboot-stable PCI hardware
        // IDs + UMD driver version rather than the volatile per-boot DXGI LUID.
        const LUID luid = device->GetAdapterLuid();
        const auto adapter = QueryStablePipelineAdapterIdentity(luid);
        const uint64_t effectiveDriverVersion =
            driverVersion != 0u ? driverVersion : adapter.driverVersion;
        header = MakeStablePipelineCacheHeader(adapter, effectiveDriverVersion, flags);
        staticSamplerDiskCacheAllowed = IsStaticSamplerDiskCacheAllowedForVendor(adapter.vendorId);
        // Unknown identities must keep the native library in memory. In
        // particular, do not read history or sweep snapshots in that case.
        if (!directory.empty() && adapter.hasHardwareIds && adapter.vendorId != 0u &&
            effectiveDriverVersion != 0u) {
            const uint64_t stableAdapterHash = ExtractStableAdapterHash(header);
            const std::wstring name = FormatStablePipelineLibraryFileName(stableAdapterHash);
            std::error_code error;
            // The PSO library and its temporary snapshots share the same root as
            // graphics replay records, whose hashed filenames may exceed MAX_PATH.
            path = pc_compat::ExtendedWin32FilePath(directory / name, error);
            if (error) {
                status = HRESULT_FROM_WIN32(error.value());
                return;
            }
            const auto root = path.parent_path();
            writerStatus = AcquirePipelineCacheWriter(root, writerLease);
            if (writerStatus == S_OK) {
                (void)detail::SweepStalePipelineLibraryTempFiles(root);
                warmCompute.writable = slowCompute.writable = true;
            }
            warmCompute.path = root / L"warm_compute_psos.txt";
            slowCompute.path = root / L"slow_compute_psos.txt";
            warmCompute.Load();
            slowCompute.Load();
        }
        lastLibraryUseMs.store(GetTickCount64(), std::memory_order_relaxed);
        if (openExisting && !path.empty()) {
            status = OpenSnapshot(path, snapshot);
            if (FAILED(status)) {
                return;
            }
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
                    snapshotPublishedOnDisk.store(true, std::memory_order_release);
                    blobBytes.store(bytes, std::memory_order_relaxed);
                    // Defer creating extra read-only ID3D12PipelineLibrary1 shards
                    // until concurrent Load*Pipeline contention occurs, avoiding
                    // eager multi-hundred-MiB driver cache duplication at startup.
                    const uint32_t targetShards = ResolveConfiguredLibraryShardCount(bytes);
                    if (targetShards > 1u) {
                        readOnlyShards.reset(new (std::nothrow) LazyReadOnlyShard[targetShards - 1u]);
                        if (readOnlyShards) {
                            configuredShardCount = targetShards;
                        }
                    }
                    return;
                }
                library.Reset();
                readOnlyShards.reset();
                configuredShardCount = 1u;
                if (!IsStaleLibrary(status)) {
                    snapshot.reset();
                    return;
                }
            }
            snapshot.reset();
        }
        status = device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(library.GetAddressOf()));
    }

    ID3D12PipelineLibrary1* EnsureReadOnlyShard(size_t roIdx) noexcept
    {
        if (!snapshot || !library || !readOnlyShards || roIdx + 1u >= configuredShardCount) {
            return nullptr;
        }
        auto& slot = readOnlyShards[roIdx];
        if (ID3D12PipelineLibrary1* existing = slot.ptr.load(std::memory_order_acquire)) {
            return existing;
        }
        if (slot.failed.load(std::memory_order_acquire)) {
            return nullptr;
        }
        const std::lock_guard initLock(readOnlyShardInitMutex);
        if (ID3D12PipelineLibrary1* existing = slot.ptr.load(std::memory_order_relaxed)) {
            return existing;
        }
        if (slot.failed.load(std::memory_order_relaxed)) {
            return nullptr;
        }
        ComPtr<ID3D12Device1> shardDevice1 = device1;
        if (!shardDevice1 && library) {
            (void)library->GetDevice(IID_PPV_ARGS(shardDevice1.GetAddressOf()));
        }
        if (!shardDevice1) {
            slot.failed.store(true, std::memory_order_release);
            return nullptr;
        }
        const auto* payload = snapshot->data + sizeof(PipelineCacheHeader);
        const size_t bytes = snapshot->size - sizeof(PipelineCacheHeader);
        ComPtr<ID3D12PipelineLibrary1> shardLib;
        if (SUCCEEDED(shardDevice1->CreatePipelineLibrary(
                payload, bytes, IID_PPV_ARGS(shardLib.GetAddressOf()))) &&
            shardLib) {
            ID3D12PipelineLibrary1* raw = shardLib.Get();
            slot.owner = std::move(shardLib);
            slot.ptr.store(raw, std::memory_order_release);
            lastReadOnlyShardUseMs.store(GetTickCount64(), std::memory_order_relaxed);
            materializedShardCount.fetch_add(1u, std::memory_order_relaxed);
            return raw;
        }
        slot.failed.store(true, std::memory_order_release);
        return nullptr;
    }

    // Releases extra read-only ID3D12PipelineLibrary1 shards once prewarm burst
    // concurrency subsides so multi-hundred-MiB driver library copies are not
    // retained in process private commit throughout steady-state 3D gameplay.
    void TrimIdleReadOnlyShards(bool force) noexcept
    {
        if (!readOnlyShards || configuredShardCount <= 1u ||
            materializedShardCount.load(std::memory_order_relaxed) <= 1u) {
            return;
        }
        if (!force) {
            if (activeLibraryLoads.load(std::memory_order_acquire) != 0u) {
                return;
            }
            const uint64_t lastUse = lastReadOnlyShardUseMs.load(std::memory_order_relaxed);
            const uint64_t nowMs = GetTickCount64();
            if (lastUse != 0ull && nowMs >= lastUse &&
                (nowMs - lastUse) < kReadOnlyShardIdleReleaseMs) {
                return;
            }
        }
        std::unique_lock<std::shared_mutex> lock(libraryMutex, std::defer_lock);
        if (force) {
            lock.lock();
        } else if (!lock.try_lock()) {
            return;
        }
        if (materializedShardCount.load(std::memory_order_relaxed) <= 1u) {
            return;
        }
        if (!force && activeLibraryLoads.load(std::memory_order_acquire) != 0u) {
            return;
        }
        std::vector<ComPtr<ID3D12PipelineLibrary1>> released;
        try {
            released.reserve(configuredShardCount - 1u);
        } catch (...) {
        }
        for (uint32_t i = 0u; i + 1u < configuredShardCount; ++i) {
            auto& slot = readOnlyShards[i];
            slot.ptr.store(nullptr, std::memory_order_release);
            slot.failed.store(false, std::memory_order_release);
            if (slot.owner) {
                try {
                    released.push_back(std::move(slot.owner));
                } catch (...) {
                    slot.owner.Reset();
                }
            }
        }
        materializedShardCount.store(library ? 1u : 0u, std::memory_order_release);
        lock.unlock();
        released.clear();
    }

    // Caller must hold libraryMutex exclusively. Reopens the primary library
    // from the on-disk .psolib snapshot if it was previously released while idle.
    HRESULT EnsurePrimaryLibraryLocked() noexcept
    try
    {
        if (library) {
            return S_OK;
        }
        if (!device1) {
            return E_FAIL;
        }
        if (snapshotPublishedOnDisk.load(std::memory_order_acquire) && !path.empty()) {
            std::unique_ptr<MappedFile> newSnap;
            const HRESULT openHr = OpenSnapshot(path, newSnap);
            if (FAILED(openHr)) {
                return openHr;
            }
            if (newSnap) {
                PipelineCacheHeader saved{};
                std::memcpy(&saved, newSnap->data, sizeof(saved));
                const auto* payload = newSnap->data + sizeof(saved);
                const size_t bytes = newSnap->size - sizeof(saved);
                if (ValidateStablePipelineCache(saved, header, payload, bytes)) {
                    ComPtr<ID3D12PipelineLibrary1> newLib;
                    const HRESULT hr = device1->CreatePipelineLibrary(
                        payload, bytes, IID_PPV_ARGS(newLib.GetAddressOf()));
                    if (SUCCEEDED(hr) && newLib) {
                        snapshot = std::move(newSnap);
                        library = std::move(newLib);
                        primaryLibraryDormant.store(false, std::memory_order_release);
                        materializedShardCount.store(1u, std::memory_order_release);
                        blobBytes.store(bytes, std::memory_order_relaxed);
                        lastLibraryUseMs.store(GetTickCount64(), std::memory_order_relaxed);
                        return S_OK;
                    }
                    // A validated snapshot can still be unavailable temporarily
                    // (for example, during commit pressure). Keep its generation
                    // and names so a later store retries the same published data.
                    if (!IsStaleLibrary(hr)) {
                        return FAILED(hr) ? hr : E_FAIL;
                    }
                }
            }
        }
        ComPtr<ID3D12PipelineLibrary1> emptyLib;
        const HRESULT hr = device1->CreatePipelineLibrary(
            nullptr, 0, IID_PPV_ARGS(emptyLib.GetAddressOf()));
        if (SUCCEEDED(hr) && emptyLib) {
            snapshot.reset();
            library = std::move(emptyLib);
            names.clear();
            generation = 0u;
            savedGeneration.store(0u, std::memory_order_release);
            snapshotPublishedOnDisk.store(false, std::memory_order_release);
            blobBytes.store(0u, std::memory_order_relaxed);
            primaryLibraryDormant.store(false, std::memory_order_release);
            materializedShardCount.store(1u, std::memory_order_release);
            lastLibraryUseMs.store(GetTickCount64(), std::memory_order_relaxed);
        }
        return hr;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    catch (...) {
        return E_FAIL;
    }

    [[nodiscard]] bool IsDirtyAndIdleForDormancy() noexcept
    {
        if (FAILED(status) || !device1 || path.empty() ||
            primaryLibraryDormant.load(std::memory_order_acquire)) {
            return false;
        }
        if (activeLibraryLoads.load(std::memory_order_acquire) != 0u ||
            pendingStoreCount.load(std::memory_order_acquire) != 0u) {
            return false;
        }
        const uint64_t lastUse = lastLibraryUseMs.load(std::memory_order_relaxed);
        const uint64_t nowMs = GetTickCount64();
        if (lastUse != 0ull && nowMs >= lastUse &&
            (nowMs - lastUse) < kPrimaryLibraryIdleReleaseMs) {
            return false;
        }
        std::unique_lock<std::mutex> saveLock(saveMutex, std::try_to_lock);
        if (!saveLock.owns_lock()) {
            return false;
        }
        std::shared_lock<std::shared_mutex> libLock(libraryMutex, std::try_to_lock);
        if (!libLock.owns_lock()) {
            return false;
        }
        return library != nullptr &&
            generation != savedGeneration.load(std::memory_order_acquire);
    }

    // Releases the primary ID3D12PipelineLibrary1 and mapped .psolib snapshot
    // once all startup PSO loading has gone idle and no unsaved stores remain.
    // D3D12 pipeline state objects loaded from a library are independent of the
    // library's lifetime; any later disk miss transparently reopens the snapshot.
    void TrimIdlePrimaryLibrary(bool force) noexcept
    {
        if (FAILED(status) || !device1 || path.empty() ||
            !snapshotPublishedOnDisk.load(std::memory_order_acquire) ||
            primaryLibraryDormant.load(std::memory_order_acquire)) {
            return;
        }
        if (!force) {
            if (activeLibraryLoads.load(std::memory_order_acquire) != 0u ||
                pendingStoreCount.load(std::memory_order_acquire) != 0u) {
                return;
            }
            const uint64_t lastUse = lastLibraryUseMs.load(std::memory_order_relaxed);
            const uint64_t nowMs = GetTickCount64();
            if (lastUse != 0ull && nowMs >= lastUse &&
                (nowMs - lastUse) < kPrimaryLibraryIdleReleaseMs) {
                return;
            }
        }
        // Canonical lock order matches Save(): saveMutex -> libraryMutex -> pendingStoresMutex.
        std::unique_lock<std::mutex> saveLock(saveMutex, std::defer_lock);
        if (force) {
            saveLock.lock();
        } else if (!saveLock.try_lock()) {
            return;
        }
        std::unique_lock<std::shared_mutex> libLock(libraryMutex, std::defer_lock);
        if (force) {
            libLock.lock();
        } else if (!libLock.try_lock()) {
            return;
        }
        if (!library || !snapshotPublishedOnDisk.load(std::memory_order_acquire) ||
            generation != savedGeneration.load(std::memory_order_acquire)) {
            return;
        }
        if (!force && activeLibraryLoads.load(std::memory_order_acquire) != 0u) {
            return;
        }
        {
            const std::lock_guard pendingLock(pendingStoresMutex);
            if (!pendingStores.empty()) {
                return;
            }
        }
        std::vector<ComPtr<ID3D12PipelineLibrary1>> releasedLibs;
        try {
            releasedLibs.reserve(configuredShardCount);
        } catch (...) {
        }
        if (readOnlyShards && configuredShardCount > 1u) {
            for (uint32_t i = 0u; i + 1u < configuredShardCount; ++i) {
                auto& slot = readOnlyShards[i];
                slot.ptr.store(nullptr, std::memory_order_release);
                slot.failed.store(false, std::memory_order_release);
                if (slot.owner) {
                    try {
                        releasedLibs.push_back(std::move(slot.owner));
                    } catch (...) {
                        slot.owner.Reset();
                    }
                }
            }
        }
        try {
            releasedLibs.push_back(std::move(library));
        } catch (...) {
            library.Reset();
        }
        std::unique_ptr<MappedFile> releasedSnapshot = std::move(snapshot);
        primaryLibraryDormant.store(true, std::memory_order_release);
        materializedShardCount.store(0u, std::memory_order_release);
        libLock.unlock();
        saveLock.unlock();
        // Release every ID3D12PipelineLibrary1 BEFORE unmapping the borrowed snapshot.
        releasedLibs.clear();
        releasedSnapshot.reset();
    }

    void InsertDedupPsoLocked(
        LoadShard& shard,
        std::wstring_view key,
        uint64_t descFingerprint,
        ComPtr<ID3D12PipelineState> pso,
        ComPtr<ID3D12PipelineState>& outEvicted)
    {
        if (!pso || descFingerprint == 0ull) {
            return;
        }
        const uint64_t seq = ++shard.useSeq;
        if (const auto it = shard.activePsos.find(key); it != shard.activePsos.end()) {
            if (!it->second.pso) {
                it->second.descFingerprint = descFingerprint;
                it->second.pso = std::move(pso);
            }
            it->second.lastUseSeq = seq;
            return;
        }
        if (shard.activePsos.size() >= kMaxActiveDedupPerShard) {
            auto victim = shard.activePsos.end();
            bool victimExclusive = false;
            uint64_t victimSeq = (std::numeric_limits<uint64_t>::max)();
            for (auto it = shard.activePsos.begin(); it != shard.activePsos.end(); ++it) {
                const bool exclusive = !it->second.pso || IsPsoExclusivelyOwned(it->second.pso.Get());
                if (victim == shard.activePsos.end() ||
                    (exclusive && !victimExclusive) ||
                    (exclusive == victimExclusive && it->second.lastUseSeq < victimSeq)) {
                    victim = it;
                    victimExclusive = exclusive;
                    victimSeq = it->second.lastUseSeq;
                }
            }
            if (victim != shard.activePsos.end()) {
                outEvicted = std::move(victim->second.pso);
                shard.activePsos.erase(victim);
                activeDedupEntries.fetch_sub(1, std::memory_order_relaxed);
            }
        }
        if (shard.activePsos.try_emplace(
                std::wstring(key), CachedPsoEntry{descFingerprint, seq, std::move(pso)}).second) {
            activeDedupEntries.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // Releases activePsos entries held solely by the dedup cache (COM refcount == 1)
    // once prewarm finishes so unused prewarmed PSOs do not pin WDDM NonLocal memory
    // or process private commit while remaining serialized inside ID3D12PipelineLibrary1.
    void PruneUnreferencedDedupPsos() noexcept
    {
        std::vector<ComPtr<ID3D12PipelineState>> dropped;
        for (auto& shard : loadShards) {
            {
                const std::lock_guard lock(shard.mutex);
                for (auto it = shard.activePsos.begin(); it != shard.activePsos.end(); ) {
                    if (!it->second.pso || IsPsoExclusivelyOwned(it->second.pso.Get())) {
                        if (it->second.pso) {
                            try {
                                dropped.push_back(std::move(it->second.pso));
                            } catch (...) {
                                it->second.pso.Reset();
                            }
                        }
                        it = shard.activePsos.erase(it);
                        activeDedupEntries.fetch_sub(1, std::memory_order_relaxed);
                    } else {
                        ++it;
                    }
                }
            }
            dropped.clear();
        }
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
        ComPtr<ID3D12PipelineState> evictedDedup;
        const std::lock_guard nameLock(shard.mutex);
        if (descFingerprint != 0ull) {
            const auto it = shard.activePsos.find(key);
            if (it != shard.activePsos.end() && it->second.pso &&
                it->second.descFingerprint == descFingerprint) {
                const HRESULT qiHr = it->second.pso->QueryInterface(iid, out);
                if (SUCCEEDED(qiHr) && *out) {
                    it->second.lastUseSeq = ++shard.useSeq;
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
            std::shared_lock<std::shared_mutex> libraryLock(libraryMutex);
            bool reopenFailed = false;
            for (int reopenAttempt = 0; !library && reopenAttempt < 2; ++reopenAttempt) {
                if (!snapshotPublishedOnDisk.load(std::memory_order_acquire) && !names.contains(key)) {
                    break;
                }
                libraryLock.unlock();
                {
                    const std::unique_lock<std::shared_mutex> reopenLock(libraryMutex);
                    if (FAILED(EnsurePrimaryLibraryLocked())) {
                        reopenFailed = true;
                        break;
                    }
                }
                libraryLock.lock();
            }
            if (reopenFailed || !library || (!snapshot && !names.contains(key))) {
                hr = E_INVALIDARG;
            } else {
                lastLibraryUseMs.store(GetTickCount64(), std::memory_order_relaxed);
                struct ActiveLoadGuard {
                    std::atomic<uint32_t>& counter;
                    uint32_t concurrency = 1u;
                    explicit ActiveLoadGuard(std::atomic<uint32_t>& c) noexcept
                        : counter(c), concurrency(c.fetch_add(1u, std::memory_order_acq_rel) + 1u) {}
                    ~ActiveLoadGuard() noexcept
                    {
                        counter.fetch_sub(1u, std::memory_order_release);
                    }
                } loadGuard(activeLibraryLoads);

                ID3D12PipelineLibrary1* targetLib = library.Get();
                bool usedReadOnlyShard = false;
                if (configuredShardCount > 1u && readOnlyShards && snapshot && loadGuard.concurrency > 1u) {
                    const size_t shardIdx = keyHash % configuredShardCount;
                    if (shardIdx > 0u) {
                        const size_t roIdx = shardIdx - 1u;
                        ID3D12PipelineLibrary1* shardPtr =
                            readOnlyShards[roIdx].ptr.load(std::memory_order_acquire);
                        if (!shardPtr) {
                            shardPtr = EnsureReadOnlyShard(roIdx);
                        }
                        if (shardPtr) {
                            targetLib = shardPtr;
                            usedReadOnlyShard = true;
                            lastReadOnlyShardUseMs.store(GetTickCount64(), std::memory_order_relaxed);
                        }
                    }
                }
                hr = load(targetLib);
                if (usedReadOnlyShard && (FAILED(hr) || !*out) && names.contains(key)) {
                    *out = nullptr;
                    hr = load(library.Get());
                }
            }
        }
        if (SUCCEEDED(hr) && *out) {
            loadedCount.fetch_add(1, std::memory_order_relaxed);
            if (descFingerprint != 0ull) {
                ComPtr<ID3D12PipelineState> pso;
                if (IsEqualIID(iid, __uuidof(ID3D12PipelineState))) {
                    pso = static_cast<ID3D12PipelineState*>(*out);
                } else {
                    (void)static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(pso.GetAddressOf()));
                }
                InsertDedupPsoLocked(shard, key, descFingerprint, std::move(pso), evictedDedup);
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
        if (!name || !name[0] || !pso || descFingerprint == 0ull) {
            return;
        }
        const std::wstring_view key(name);
        const size_t slot = PipelineNameHash{}(key) % loadShards.size();
        auto& shard = loadShards[slot];
        ComPtr<ID3D12PipelineState> evictedDedup;
        {
            const std::lock_guard lock(shard.mutex);
            InsertDedupPsoLocked(shard, key, descFingerprint, pso, evictedDedup);
        }
    }
    catch (...) {
    }

    // libraryMutex must be held exclusively by the caller.
    HRESULT StoreLocked(const wchar_t* name, ID3D12PipelineState* pso)
    {
        if (!library) {
            const HRESULT reopenHr = EnsurePrimaryLibraryLocked();
            if (FAILED(reopenHr) || !library) {
                return FAILED(reopenHr) ? reopenHr : E_FAIL;
            }
        }
        lastLibraryUseMs.store(GetTickCount64(), std::memory_order_relaxed);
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

    HRESULT DrainPendingStores() noexcept
    try
    {
        if (pendingStoreCount.load(std::memory_order_acquire) == 0u) {
            return S_FALSE;
        }
        // Only the drainer erases entries, while holding libraryMutex. A
        // concurrent recording may insert or rehash, which does not invalidate
        // references to queued entries. Snapshot one pass without blocking
        // those producers while the driver executes StorePipeline.
        const std::unique_lock<std::shared_mutex> lock(libraryMutex);
        std::vector<const decltype(pendingStores)::value_type*> pending;
        {
            const std::lock_guard pendingLock(pendingStoresMutex);
            pending.reserve(pendingStores.size());
            for (const auto& entry : pendingStores) {
                pending.push_back(&entry);
            }
        }
        HRESULT result = S_OK;
        for (const auto* entry : pending) {
            const HRESULT hr = StoreLocked(entry->first.c_str(), entry->second.Get());
            if (FAILED(hr)) {
                pendingStoreFailureCount.fetch_add(1u, std::memory_order_relaxed);
                if (SUCCEEDED(result)) {
                    result = hr;
                }
                continue;
            }
            decltype(pendingStores)::node_type completed;
            {
                const std::lock_guard pendingLock(pendingStoresMutex);
                completed = pendingStores.extract(entry->first);
                pendingStoreCount.fetch_sub(1u, std::memory_order_release);
            }
        }
        return result;
    }
    catch (const std::bad_alloc&) {
        pendingStoreFailureCount.fetch_add(1u, std::memory_order_relaxed);
        return E_OUTOFMEMORY;
    }
    catch (...) {
        pendingStoreFailureCount.fetch_add(1u, std::memory_order_relaxed);
        return E_FAIL;
    }

    HRESULT Save(bool force, bool forceRewrite = false)
    {
        if (FAILED(status)) {
            return status;
        }
        const std::lock_guard saveLock(saveMutex);
        const HRESULT pendingHr = DrainPendingStores();
        const auto withPendingStatus = [pendingHr](HRESULT hr) noexcept {
            return SUCCEEDED(hr) && FAILED(pendingHr) ? pendingHr : hr;
        };
        if (path.empty()) {
            return withPendingStatus(S_FALSE);
        }
        if (writerStatus != S_OK) {
            // A competing library may serve the published snapshot and make
            // local stores. It has no authority to publish its stale view.
            const std::shared_lock libraryLock(libraryMutex);
            return withPendingStatus(
                force && (forceRewrite || generation != savedGeneration.load(std::memory_order_acquire))
                    ? writerStatus : S_FALSE);
        }
        const auto now = Clock::now();
        if (!force && !forceRewrite && lastSaveAttempt != Clock::time_point::min() &&
            now - lastSaveAttempt < pso_internal::kDefaultLibrarySaveInterval) {
            return withPendingStatus(S_FALSE);
        }
        const HRESULT csHr = warmCompute.Save();
        const HRESULT slowHr = slowCompute.Save();
        const HRESULT warmHr = FAILED(csHr) ? csHr : (FAILED(slowHr) ? slowHr :
            (csHr == S_OK || slowHr == S_OK ? S_OK : S_FALSE));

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
            std::shared_lock<std::shared_mutex> libraryLock(libraryMutex);
            if (!forceRewrite && generation == savedGeneration.load(std::memory_order_acquire)) {
                if (warmHr == S_OK) {
                    lastSaveAttempt = now;
                }
                return withPendingStatus(warmHr);
            }
            if (!library) {
                libraryLock.unlock();
                const std::unique_lock<std::shared_mutex> reopenLock(libraryMutex);
                const HRESULT reopenHr = EnsurePrimaryLibraryLocked();
                if (FAILED(reopenHr) || !library) {
                    return FAILED(reopenHr) ? reopenHr : E_FAIL;
                }
                if (!forceRewrite && generation == savedGeneration.load(std::memory_order_acquire)) {
                    if (warmHr == S_OK) {
                        lastSaveAttempt = now;
                    }
                    return withPendingStatus(warmHr);
                }
                lastSaveAttempt = now;
                initialBytes = library->GetSerializedSize();
            } else {
                lastSaveAttempt = now;
                initialBytes = library->GetSerializedSize();
            }
        }
        if (!initialBytes || initialBytes > (std::numeric_limits<size_t>::max)() - sizeof(saved) ||
            initialBytes > static_cast<uint64_t>((std::numeric_limits<LONGLONG>::max)()) - sizeof(saved)) {
            return E_FAIL;
        }
        // Shed extra read-only shards before mapping the temporary output snapshot
        // so Save() does not overlap with multi-hundred-MiB read-only driver copies.
        TrimIdleReadOnlyShards(/*force=*/true);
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
                    if (!forceRewrite && generation == savedGeneration.load(std::memory_order_acquire)) {
                        return withPendingStatus(warmHr);
                    }
                    if (!library) return E_FAIL;
                    neededBytes = library->GetSerializedSize();
                    if (neededBytes == allocatedBytes || attempt == 2) {
                        if (neededBytes != allocatedBytes) {
                            hr = remapOutput(neededBytes);
                            if (FAILED(hr)) return hr;
                        }
                        writtenGeneration = generation;
                        hr = library->Serialize(output.data + sizeof(saved), neededBytes);
                        if (FAILED(hr)) return hr;
                        saved.payloadBytes = neededBytes;
                        serialized = true;
                        break;
                    }
                }
                allocatedBytes = neededBytes;
                hr = remapOutput(allocatedBytes);
                if (FAILED(hr)) return hr;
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
        savedGeneration.store(writtenGeneration, std::memory_order_release);
        snapshotPublishedOnDisk.store(true, std::memory_order_release);
        blobBytes.store(saved.payloadBytes, std::memory_order_relaxed);
        saveCount.fetch_add(1, std::memory_order_relaxed);
        return withPendingStatus(FAILED(warmHr) ? warmHr : S_OK);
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

TranslatedPipelineLibrary::~TranslatedPipelineLibrary() { SaveIfDirty(true); }
HRESULT TranslatedPipelineLibrary::Status() const noexcept { return impl_->status; }
const std::filesystem::path& TranslatedPipelineLibrary::Path() const noexcept { return impl_->path; }
bool TranslatedPipelineLibrary::CanPersistToDisk() const noexcept { return impl_->writerStatus == S_OK; }
bool TranslatedPipelineLibrary::StaticSamplerDiskCacheAllowed() const noexcept { return impl_->staticSamplerDiskCacheAllowed; }
bool TranslatedPipelineLibrary::IsWarmLibrary() const noexcept { return impl_->warmOnDisk; }
bool TranslatedPipelineLibrary::IsWarmCacheServing() const noexcept { return impl_->IsWarmServing(); }
uint32_t TranslatedPipelineLibrary::LibraryShardCount() const noexcept { return impl_->configuredShardCount; }

bool TranslatedPipelineLibrary::CanUseDeterministicStaticSamplerKey(
    bool hasStaticSamplers, bool allStaticSamplersPrimed) const noexcept
{
    return !hasStaticSamplers || (impl_->staticSamplerDiskCacheAllowed && allStaticSamplersPrimed);
}

PipelineLibraryTelemetry TranslatedPipelineLibrary::Telemetry() const noexcept
{
    PipelineLibraryTelemetry t{};
    t.loadedCount = impl_->loadedCount.load(std::memory_order_relaxed);
    t.storedCount = impl_->storedCount.load(std::memory_order_relaxed);
    t.pendingStoreFailureCount = impl_->pendingStoreFailureCount.load(std::memory_order_relaxed);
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
    t.materializedLibraryShardCount = impl_->materializedShardCount.load(std::memory_order_relaxed);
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
    uint64_t h = detail::kFnv1a64OffsetBasis;
    const uint8_t tag = 'C';
    h = detail::Fnv1a64Update(h, &tag, sizeof(tag));
    h = detail::Fnv1a64Update(h, &desc.pRootSignature, sizeof(desc.pRootSignature));
    h = detail::Fnv1a64Update(h, &desc.NodeMask, sizeof(desc.NodeMask));
    h = detail::Fnv1a64Update(h, &desc.Flags, sizeof(desc.Flags));
    h = HashBytecode64(h, desc.CS);
    return FinalizeFingerprint(h);
}

uint64_t TranslatedPipelineLibrary::FingerprintGraphicsDesc(
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    uint64_t h = detail::kFnv1a64OffsetBasis;
    const uint8_t tag = 'G';
    h = detail::Fnv1a64Update(h, &tag, sizeof(tag));
    h = detail::Fnv1a64Update(h, &desc.pRootSignature, sizeof(desc.pRootSignature));
    h = HashBytecode64(h, desc.VS);
    h = HashBytecode64(h, desc.PS);
    h = HashBytecode64(h, desc.DS);
    h = HashBytecode64(h, desc.HS);
    h = HashBytecode64(h, desc.GS);
    const uint64_t fixedHash = detail::HashGraphicsFixedState(desc, false);
    h = detail::Fnv1a64Update(h, &fixedHash, sizeof(fixedHash));
    return FinalizeFingerprint(h);
}

uint64_t TranslatedPipelineLibrary::FingerprintStreamDesc(
    const D3D12_PIPELINE_STATE_STREAM_DESC& desc) noexcept
{
    uint64_t h = detail::kFnv1a64OffsetBasis;
    const uint8_t tag = 'S';
    h = detail::Fnv1a64Update(h, &tag, sizeof(tag));
    h = detail::Fnv1a64Update(h, &desc.SizeInBytes, sizeof(desc.SizeInBytes));
    if (!desc.pPipelineStateSubobjectStream || desc.SizeInBytes == 0u) {
        return FinalizeFingerprint(h);
    }
    const auto* base = static_cast<const std::byte*>(desc.pPipelineStateSubobjectStream);
    size_t offset = 0u;
    while (offset + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= desc.SizeInBytes) {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type{};
        std::memcpy(&type, base + offset, sizeof(type));
        h = detail::Fnv1a64Update(h, &type, sizeof(type));
        bool ok = false;
        switch (type) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:        ok = AdvanceStreamSubobject<ID3D12RootSignature*>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:                    ok = AdvanceStreamSubobject<D3D12_SHADER_BYTECODE>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:                 ok = AdvanceStreamSubobject<D3D12_BLEND_DESC>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:             ok = AdvanceStreamSubobject<UINT>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:            ok = AdvanceStreamSubobject<D3D12_RASTERIZER_DESC>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1:           ok = AdvanceStreamSubobject<D3D12_RASTERIZER_DESC1>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2:           ok = AdvanceStreamSubobject<D3D12_RASTERIZER_DESC2>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:         ok = AdvanceStreamSubobject<D3D12_DEPTH_STENCIL_DESC>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:        ok = AdvanceStreamSubobject<D3D12_DEPTH_STENCIL_DESC1>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2:        ok = AdvanceStreamSubobject<D3D12_DEPTH_STENCIL_DESC2>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:          ok = AdvanceStreamSubobject<D3D12_INPUT_LAYOUT_DESC>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:         ok = AdvanceStreamSubobject<D3D12_STREAM_OUTPUT_DESC>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:    ok = AdvanceStreamSubobject<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:    ok = AdvanceStreamSubobject<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: ok = AdvanceStreamSubobject<D3D12_RT_FORMAT_ARRAY>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:  ok = AdvanceStreamSubobject<DXGI_FORMAT>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:           ok = AdvanceStreamSubobject<DXGI_SAMPLE_DESC>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:            ok = AdvanceStreamSubobject<D3D12_CACHED_PIPELINE_STATE>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:                 ok = AdvanceStreamSubobject<D3D12_PIPELINE_STATE_FLAGS>(base, desc.SizeInBytes, offset, h); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:       ok = AdvanceStreamSubobject<D3D12_VIEW_INSTANCING_DESC>(base, desc.SizeInBytes, offset, h); break;
        default: break;
        }
        if (!ok) {
            h = detail::Fnv1a64Update(h, base + offset, desc.SizeInBytes - offset);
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
    bool inserted = false;
    {
        const std::lock_guard pendingLock(impl_->pendingStoresMutex);
        inserted = impl_->pendingStores.try_emplace(std::wstring(name), pso).second;
        if (inserted) {
            impl_->pendingStoreCount.fetch_add(1u, std::memory_order_release);
        }
    }
    return inserted ? S_OK : S_FALSE;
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
    RecordColdCompileUs(elapsedUs);
}
void TranslatedPipelineLibrary::RecordInFlightCoalesced() noexcept { impl_->inFlightCoalescedCount.fetch_add(1, std::memory_order_relaxed); }
void TranslatedPipelineLibrary::NoteLazyRegistered() noexcept { impl_->lazyRegisteredCount.fetch_add(1, std::memory_order_relaxed); }
void TranslatedPipelineLibrary::NoteLazyMaterialized(bool cacheHit, bool dedupHit) noexcept
{
    // 128-way dedup hits are already counted once at the authoritative point
    // inside Impl::TryLoad(); do not double-count lazyDedupHitCount here.
    (void)dedupHit;
    impl_->lazyMaterializedCount.fetch_add(1, std::memory_order_relaxed);
    if (cacheHit) impl_->lazyCacheHitCount.fetch_add(1, std::memory_order_relaxed);
}
void TranslatedPipelineLibrary::NotePrewarmSubmitted() noexcept { impl_->prewarmSubmittedCount.fetch_add(1, std::memory_order_relaxed); }
void TranslatedPipelineLibrary::NotePrewarmCompleted() noexcept { impl_->prewarmCompletedCount.fetch_add(1, std::memory_order_relaxed); }
void TranslatedPipelineLibrary::RecordQueueWaitUs(uint64_t elapsedUs) noexcept { impl_->queueWaitTiming.Record(elapsedUs); }
void TranslatedPipelineLibrary::RecordPrepareUs(uint64_t elapsedUs) noexcept { impl_->prepareTiming.Record(elapsedUs); }
// Single accounting entry for cold-compile time: scalar totals and the
// stage-timing ledger advance together on both the synchronous executor
// path (RecordColdCompileUs) and the async worker path (RecordCompileMiss).
void TranslatedPipelineLibrary::RecordColdCompileUs(uint64_t elapsedUs) noexcept
{
    impl_->compileMissCount.fetch_add(1, std::memory_order_relaxed);
    impl_->totalCompileUs.fetch_add(elapsedUs, std::memory_order_relaxed);
    impl_->coldCompileTiming.Record(elapsedUs);
}
void TranslatedPipelineLibrary::RecordMemoryThrottleUs(uint64_t elapsedUs) noexcept { impl_->memoryThrottleTiming.Record(elapsedUs); }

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

void TranslatedPipelineLibrary::RegisterIdleTrimHook(const void* tag, IdleTrimHook hook) noexcept
try
{
    if (!tag || !hook) {
        return;
    }
    const std::lock_guard lock(impl_->idleTrimHooksMutex);
    for (auto& entry : impl_->idleTrimHooks) {
        if (entry.first == tag) {
            entry.second = std::move(hook);
            return;
        }
    }
    impl_->idleTrimHooks.emplace_back(tag, std::move(hook));
}
catch (...) {
}

void TranslatedPipelineLibrary::UnregisterIdleTrimHook(const void* tag) noexcept
{
    if (!tag) {
        return;
    }
    std::unique_lock lock(impl_->idleTrimHooksMutex);
    auto& hooks = impl_->idleTrimHooks;
    hooks.erase(
        std::remove_if(hooks.begin(), hooks.end(),
            [tag](const auto& entry) { return entry.first == tag; }),
        hooks.end());
    // Wait for any in-flight external TrimIdleState callback batch to finish
    // before returning so callers can safely destroy state captured by hooks.
    if (t_inIdleTrimHookDepth == 0u) {
        impl_->idleTrimHooksCv.wait(lock, [&]() noexcept {
            return impl_->activeIdleTrimCalls == 0u;
        });
    }
}

void TranslatedPipelineLibrary::SaveUsageHistory() noexcept
{
    (void)impl_->warmCompute.Save();
    (void)impl_->slowCompute.Save();
    (void)impl_->DrainPendingStores();
    // Flush dirty stores on the background saver thread once loads settle so
    // TrimIdlePrimaryLibrary sees generation == savedGeneration and releases
    // the multi-hundred-MiB primary ID3D12PipelineLibrary1 + .psolib mapping.
    if (impl_->IsDirtyAndIdleForDormancy()) {
        (void)SaveIfDirty(/*force=*/false);
    }
    TrimIdleState(/*force=*/false);
}

void TranslatedPipelineLibrary::TrimIdleState(bool force) noexcept
{
    const uint64_t nowMs = GetTickCount64();
    AdvancePsoLruClockMs(nowMs);
    // Sync 3D-frame LRU threshold before firing eviction hooks so registry
    // EvictColdOverlays observes the active runtime policy.
    (void)ColdPsoLruIdleThresholdFrames();
    // Commit pending stores before running eviction hooks so every compiled PSO
    // is safely retained inside ID3D12PipelineLibrary1 / .psolib before any cold
    // slot releases its live ID3D12PipelineState reference.
    (void)impl_->DrainPendingStores();
    if (SUCCEEDED(impl_->status)) {
        std::vector<IdleTrimHook> hooksSnapshot;
        bool enteredTrim = false;
        try {
            const std::lock_guard lock(impl_->idleTrimHooksMutex);
            hooksSnapshot.reserve(impl_->idleTrimHooks.size());
            for (const auto& entry : impl_->idleTrimHooks) {
                if (entry.second) {
                    hooksSnapshot.push_back(entry.second);
                }
            }
            if (!hooksSnapshot.empty()) {
                ++impl_->activeIdleTrimCalls;
                enteredTrim = true;
            }
        } catch (...) {
        }
        if (enteredTrim) {
            ++t_inIdleTrimHookDepth;
            for (const auto& hook : hooksSnapshot) {
                try {
                    hook(nowMs, force);
                } catch (...) {
                }
            }
            --t_inIdleTrimHookDepth;
            const std::lock_guard lock(impl_->idleTrimHooksMutex);
            if (impl_->activeIdleTrimCalls > 0u) {
                --impl_->activeIdleTrimCalls;
            }
            if (impl_->activeIdleTrimCalls == 0u) {
                impl_->idleTrimHooksCv.notify_all();
            }
        }
    }
    impl_->TrimIdleReadOnlyShards(force);
    impl_->TrimIdlePrimaryLibrary(force);
    impl_->PruneUnreferencedDedupPsos();
}

bool TranslatedPipelineLibrary::IsPrimaryLibraryDormant() const noexcept
{
    return impl_->primaryLibraryDormant.load(std::memory_order_acquire);
}

void AdvancePsoLruClockMs(uint64_t nowMs) noexcept
{
    if (nowMs != 0ull) {
        g_psoLruClockMs.store(nowMs, std::memory_order_relaxed);
    }
}

uint64_t CurrentPsoLruClockMs() noexcept
{
    const uint64_t cached = g_psoLruClockMs.load(std::memory_order_relaxed);
    return cached != 0ull ? cached : GetTickCount64();
}

bool ColdPsoLruEvictionEnabled() noexcept
{
    if (ShouldBypassTranslatedEnvCache()) {
        return pso_internal::ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PSO_LRU_EVICT");
    }
    static const bool enabled =
        pso_internal::ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PSO_LRU_EVICT");
    return enabled;
}

uint64_t ColdPsoLruIdleThresholdMs() noexcept
{
    if (ShouldBypassTranslatedEnvCache()) {
        return ReadClampedEnvU64(
            L"PC_COMPAT_D3D12_PSO_LRU_IDLE_MS",
            kDefaultColdPsoLruIdleMs, kMinColdPsoLruIdleMs, kMaxColdPsoLruIdleMs);
    }
    static const uint64_t cached = ReadClampedEnvU64(
        L"PC_COMPAT_D3D12_PSO_LRU_IDLE_MS",
        kDefaultColdPsoLruIdleMs, kMinColdPsoLruIdleMs, kMaxColdPsoLruIdleMs);
    return cached;
}

uint64_t ColdPsoLruIdleThresholdFrames() noexcept
{
    if (ShouldBypassTranslatedEnvCache()) {
        const uint64_t val = ReadClampedEnvU64(
            L"PC_COMPAT_D3D12_PSO_LRU_IDLE_FRAMES",
            kDefaultColdPsoLruIdleFrames, kMinColdPsoLruIdleFrames, kMaxColdPsoLruIdleFrames);
        pc_compat::scarlett_pipeline::SetPsoLruIdleThresholdFrames(val);
        return val;
    }
    static const uint64_t cached = []() noexcept {
        const uint64_t val = ReadClampedEnvU64(
            L"PC_COMPAT_D3D12_PSO_LRU_IDLE_FRAMES",
            kDefaultColdPsoLruIdleFrames, kMinColdPsoLruIdleFrames, kMaxColdPsoLruIdleFrames);
        pc_compat::scarlett_pipeline::SetPsoLruIdleThresholdFrames(val);
        return val;
    }();
    return cached;
}

uint64_t ColdTemplateIdleThresholdFrames() noexcept
{
    const uint64_t psoFrames = ColdPsoLruIdleThresholdFrames();
    return (std::min)(kDefaultColdTemplateIdleFrames, psoFrames);
}

size_t ColdPsoLruMinResidentSlots() noexcept
{
    if (ShouldBypassTranslatedEnvCache()) {
        return static_cast<size_t>(ReadClampedEnvU64(
            L"PC_COMPAT_D3D12_PSO_LRU_MIN_RESIDENT",
            kDefaultColdPsoLruMinResident, 0ull, kMaxColdPsoLruMinResident));
    }
    static const size_t cached = static_cast<size_t>(ReadClampedEnvU64(
        L"PC_COMPAT_D3D12_PSO_LRU_MIN_RESIDENT",
        kDefaultColdPsoLruMinResident, 0ull, kMaxColdPsoLruMinResident));
    return cached;
}

} // namespace pc_compat::translated_shader_cache
