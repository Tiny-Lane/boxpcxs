#if defined(PC_COMPAT_ENABLE_OWNED_CPP_COMPUTE_PILOT)

#include "compute_shader_compiler.h"
#include "pso_cache_record.h"
#include "translated_pipeline_library.h"
#include "common/sha256.h"
#include "common/win32_file_path.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <new>
#include <string_view>
#include <utility>

namespace pc_compat::translated_shader_cache::owned_cpp_compute {
namespace {

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
constexpr wchar_t kRunRoot[] = LR"(F:\GTAVI\GTA6.Xbox.v1.0.2.1-CYBERLEEK\project\boxpcxs-validation-evidence-20261212\cpp-shader-psocache-pilot-v0-20261213\runs)";

enum Counter : std::uint32_t {
    LowerCalls, CompilerCalls, ValidatorCalls, RootCreateCalls, LibraryLoadCalls,
    NativeCreateCalls, LibraryStoreCalls, PublishCalls, FromDedup,
    RecipeHr, RootHr, LoadHr, CreateHr, StoreHr, PublishHr, Count
};
constexpr std::uint32_t kColdStore = 1u, kWarmOnly = 2u;
constexpr std::size_t kMaxPrivateBlob = 64u * 1024u * 1024u;
constexpr wchar_t kRecordName[] = L"compute.bppso";
using Bytes = std::vector<std::uint8_t>;

bool SafeLeaf(std::wstring_view name, std::wstring_view prefix) noexcept
{
    return name.size() > prefix.size() && name.size() <= 80 && name.starts_with(prefix) &&
        std::all_of(name.begin(), name.end(), [](wchar_t c) {
            return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
                   (c >= L'0' && c <= L'9') || c == L'-' || c == L'_';
        });
}

bool PhysicalDirectory(const fs::path& path)
{
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) &&
        !(attrs & FILE_ATTRIBUTE_REPARSE_POINT) && fs::canonical(path) == path;
}

bool OwnedPath(const fs::path& path)
{
    const fs::path runs(kRunRoot);
    const auto parent = path.parent_path();
    return path.is_absolute() && path == path.lexically_normal() &&
        SafeLeaf(parent.filename().native(), L"pilot-run-") &&
        SafeLeaf(path.filename().native(), L"owned-cpp-compute-") &&
        parent.parent_path() == runs && PhysicalDirectory(runs) && PhysicalDirectory(parent);
}

HRESULT Absent(const fs::path& path) noexcept
{
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
        return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
    const DWORD err = GetLastError();
    return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32(err);
}

struct FileHandle {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~FileHandle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    FileHandle() = default;
    FileHandle(const FileHandle&) = delete;
    FileHandle& operator=(const FileHandle&) = delete;
};

HRESULT FileFailure() noexcept
{
    const DWORD error = GetLastError();
    return error ? HRESULT_FROM_WIN32(error) : E_FAIL;
}

HRESULT ReadPrivateFile(const fs::path& path, std::size_t limit, Bytes& out)
{
    // Match the library's Win32 path when reopening its private snapshot.
    std::error_code pathError;
    const auto ioPath = ExtendedWin32FilePath(path, pathError);
    if (pathError) return HRESULT_FROM_WIN32(pathError.value());
    FileHandle file;
    file.value = CreateFileW(ioPath.c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file.value == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
            ? S_FALSE : HRESULT_FROM_WIN32(error);
    }
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER length{};
    if (!GetFileInformationByHandle(file.value, &info) || !GetFileSizeEx(file.value, &length))
        return FileFailure();
    if ((info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        GetFileType(file.value) != FILE_TYPE_DISK || length.QuadPart <= 0 ||
        static_cast<std::uint64_t>(length.QuadPart) > limit)
        return E_INVALIDARG;
    const auto resolved = fs::canonical(ioPath, pathError);
    if (pathError) return HRESULT_FROM_WIN32(pathError.value());
    const auto resolvedIoPath = ExtendedWin32FilePath(resolved, pathError);
    if (pathError) return HRESULT_FROM_WIN32(pathError.value());
    if (resolvedIoPath != ioPath) return E_INVALIDARG;
    Bytes bytes(static_cast<std::size_t>(length.QuadPart));
    DWORD got = 0;
    if (!ReadFile(file.value, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr)) return FileFailure();
    if (got != bytes.size()) return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
    out.swap(bytes);
    return S_OK;
}

HRESULT PublishRecord(const fs::path& directory, std::span<const std::uint8_t> bytes)
{
    if (bytes.empty() || bytes.size() > MaxCacheRecordBytes()) return E_INVALIDARG;
    const auto file = directory / kRecordName;
    const auto temp = directory / L"compute.bppso.tmp";
    HRESULT status = S_OK;
    {
        FileHandle handle;
        handle.value = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr,
            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle.value == INVALID_HANDLE_VALUE) return FileFailure();
        DWORD written = 0;
        if (!WriteFile(handle.value, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr))
            status = FileFailure();
        else if (written != bytes.size())
            status = HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
        else if (!FlushFileBuffers(handle.value))
            status = FileFailure();
    }
    if (status == S_OK && !MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_WRITE_THROUGH))
        status = FileFailure();
    if (status != S_OK) (void)DeleteFileW(temp.c_str()); // Only the CREATE_NEW file we own.
    return status;
}

CacheIdentity RecordIdentity(const PipelineCacheHeader& scope)
{
    // The scope is reconstructed from the current hardware, driver, module
    // and fixed flags, not trusted from a file. A's setup/disk format is not B.
    constexpr std::string_view domain = "BOXPCXS-CPP-COMPUTE-REPLAY-V1";
    std::array<std::uint8_t, domain.size() + sizeof(scope)> bytes{};
    std::copy(domain.begin(), domain.end(), bytes.begin());
    static_assert(sizeof(scope) == 64);
    std::memcpy(bytes.data() + domain.size(), &scope, sizeof(scope));
    return ComputeSha256Array(bytes.data(), bytes.size());
}

bool ValidNativeSnapshot(std::span<const std::uint8_t> bytes, const PipelineCacheHeader& scope) noexcept
{
    if (bytes.size() <= sizeof(PipelineCacheHeader)) return false;
    PipelineCacheHeader header{};
    std::memcpy(&header, bytes.data(), sizeof(header));
    const auto payload = bytes.subspan(sizeof(header));
    return ValidateStablePipelineCache(header, scope,
        reinterpret_cast<const std::byte*>(payload.data()), payload.size());
}

void RecordShader(const CompiledTrialRecipe& shader, HRESULT hr, std::uint32_t* counters) noexcept
{
    counters[LowerCalls] = shader.lowerCalls;
    counters[CompilerCalls] = shader.compileCalls;
    counters[ValidatorCalls] = shader.validateCalls;
    counters[RecipeHr] = static_cast<std::uint32_t>(hr);
}
std::wstring PilotKey(const CompiledTrialRecipe& recipe)
{
    // The host descriptor is always compute, NodeMask=0 and Flags=NONE. Those
    // fixed values and the producer version are part of this separate domain;
    // neither a guest source SHA nor a transient root COM pointer identifies it.
    constexpr std::string_view domain = "BOXPCXS-OWNED-CPP-COMPUTE-V1:CS:NodeMask0:FlagsNone";
    const auto rootSha = ComputeSha256Array(recipe.serializedRoot.data(), recipe.serializedRoot.size());
    const auto shaderSha = ComputeSha256Array(recipe.signedDxil.data(), recipe.signedDxil.size());
    std::array<std::uint8_t, domain.size() + 64u> material{};
    for (std::size_t i = 0; i < domain.size(); ++i) material[i] = static_cast<std::uint8_t>(domain[i]);
    const auto tail = std::copy(rootSha.begin(), rootSha.end(), material.begin() + domain.size());
    std::copy(shaderSha.begin(), shaderSha.end(), tail);
    const auto identity = ComputeSha256Array(material.data(), material.size());
    return BuildUnifiedComputePsoCacheKey(identity, false, nullptr, false, 0u);
}

HRESULT PrepareNative(ID3D12Device& device, CompiledTrialRecipe&& recipe,
    std::uint32_t* counters, PreparedComputePso& out,
    std::shared_ptr<const CompiledTrialRecipe>& owner)
{
    if (recipe.signedDxil.empty() || recipe.signedDxil.size() > 1024u * 1024u ||
        recipe.serializedRoot.empty() || recipe.serializedRoot.size() > 4096u) return E_FAIL;
    owner = std::make_shared<const CompiledTrialRecipe>(std::move(recipe));
    // Non-guest native fixture only. A native root and an owned DXIL span are
    // reused unchanged for Load/Create. No fake guest translated plan/PCSH.
    out.dxil = DxilBytecode(owner, std::span<const std::uint8_t>(owner->signedDxil));
    out.cacheKey = PilotKey(*owner);
    ++counters[RootCreateCalls];
    const HRESULT hr = device.CreateRootSignature(0u, owner->serializedRoot.data(),
        owner->serializedRoot.size(), IID_PPV_ARGS(out.rootSignature.GetAddressOf()));
    counters[RootHr] = static_cast<std::uint32_t>(hr);
    if (hr != S_OK || !out.rootSignature) return FAILED(hr) ? hr : E_FAIL;
    out.descFingerprint = TranslatedPipelineLibrary::FingerprintComputeDesc(out.MakeDesc());
    return S_OK;
}

HRESULT RunCold(ID3D12Device& device, const fs::path& directory, const PipelineCacheHeader& scope,
    std::uint32_t* counters, ComPtr<ID3D12RootSignature>& root, ComPtr<ID3D12PipelineState>& pso)
{
    HRESULT hr = Absent(directory);
    if (hr != S_OK) return hr;
    CompiledTrialRecipe recipe;
    hr = CompileFixedRecipe(recipe);
    RecordShader(recipe, hr, counters);
    if (hr != S_OK) return hr;
    if (recipe.lowerCalls != 1u || recipe.compileCalls != 1u || recipe.validateCalls != 1u)
        return E_FAIL;

    PreparedComputePso prepared;
    std::shared_ptr<const CompiledTrialRecipe> owner;
    hr = PrepareNative(device, std::move(recipe), counters, prepared, owner);
    if (hr != S_OK) return hr;
    const auto desc = prepared.MakeDesc();

    // Never overwrite or repurpose an earlier run. The library's ordinary
    // snapshot is an exclusive cold staging file, not a second durable cache.
    if (!CreateDirectoryW(directory.c_str(), nullptr)) return FileFailure();
    if (!PhysicalDirectory(directory)) return E_INVALIDARG;
    const auto stage = directory / FormatStablePipelineLibraryFileName(ExtractStableAdapterHash(scope));
    {
        TranslatedPipelineLibrary library(&device, directory, 0u, 0u, false,
            TranslatedPipelineLibrary::DiskMode::DeferredPublish);
        if (FAILED(library.Status())) return library.Status();
        if (library.Path().filename() != stage.filename() ||
            !CanUseDiskLibraryForPsoCacheKey(prepared.cacheKey, library.StaticSamplerDiskCacheAllowed()))
            return E_FAIL;
        if (!library.CanPersistToDisk()) return HRESULT_FROM_WIN32(ERROR_BUSY);
        ++counters[NativeCreateCalls];
        hr = device.CreateComputePipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf()));
        counters[CreateHr] = static_cast<std::uint32_t>(hr);
        if (hr != S_OK || !pso) return FAILED(hr) ? hr : E_FAIL;
        ++counters[LibraryStoreCalls];
        hr = library.StorePipelineWithFingerprint(prepared.cacheKey.c_str(), pso.Get(), prepared.descFingerprint);
        counters[StoreHr] = static_cast<std::uint32_t>(hr);
        if (hr != S_OK) return hr;
        hr = library.PublishPrewarmSnapshot();
        if (hr != S_OK) return hr;
    } // Release the native library and its writer lease before retiring staging.
    Bytes nativeSnapshot;
    hr = ReadPrivateFile(stage, kMaxPrivateBlob, nativeSnapshot);
    if (hr != S_OK || !ValidNativeSnapshot(nativeSnapshot, scope)) return FAILED(hr) ? hr : E_FAIL;
    Bytes record;
    if (!EncodeCacheRecord(RecordIdentity(scope),
            {owner->signedDxil, owner->serializedRoot, nativeSnapshot}, record)) return E_FAIL;
    std::error_code pathError;
    const auto stageIoPath = ExtendedWin32FilePath(stage, pathError);
    if (pathError) return HRESULT_FROM_WIN32(pathError.value());
    if (!DeleteFileW(stageIoPath.c_str())) return FileFailure(); // Exact file in our exclusive cold leaf.

    ++counters[PublishCalls];
    hr = PublishRecord(directory, record);
    counters[PublishHr] = static_cast<std::uint32_t>(hr);
    if (hr != S_OK) return hr;
    root = std::move(prepared.rootSignature);
    return S_OK;
}

struct WarmComputeSession {
    PreparedComputePso prepared;
    std::unique_ptr<TranslatedPipelineLibrary> library;
};

HRESULT OpenWarmCompute(ID3D12Device& device, const fs::path& directory, const PipelineCacheHeader& scope,
    std::uint32_t* counters, WarmComputeSession& session)
{
    if (!PhysicalDirectory(directory)) return E_INVALIDARG;
    Bytes record;
    HRESULT hr = ReadPrivateFile(directory / kRecordName, MaxCacheRecordBytes(), record);
    if (hr != S_OK) return hr;
    auto bytes = std::make_shared<const Bytes>(std::move(record));
    CacheRecordView contents{};
    if (!DecodeCacheRecord(*bytes, RecordIdentity(scope), contents)) return S_FALSE;

    CompiledTrialRecipe recipe;
    hr = RestoreFixedRecipe(contents.shader, contents.root, recipe);
    RecordShader(recipe, hr, counters);
    if (hr != S_OK) return hr;
    if (recipe.lowerCalls != 0u || recipe.compileCalls != 0u || recipe.validateCalls != 1u)
        return E_FAIL;

    std::shared_ptr<const CompiledTrialRecipe> owner;
    hr = PrepareNative(device, std::move(recipe), counters, session.prepared, owner);
    if (hr != S_OK) return hr;

    // Aliasing ownership pins the complete record even when the outer
    // reader leaves scope and a native library still borrows the PCPL bytes.
    const auto nativeSize = contents.nativeSnapshot.size();
    std::shared_ptr<const std::uint8_t> snapshot(std::move(bytes), contents.nativeSnapshot.data());
    contents = {}; // No borrowed views or reader owner survive the transfer to the library.
    hr = OpenOwnedReadOnlyPipelineSnapshot(&device, std::move(snapshot), nativeSize, session.library);
    if (hr != S_OK) return hr;
    return session.library && !session.library->CanPersistToDisk() && session.library->IsWarmLibrary()
        ? S_OK : E_FAIL;
}

HRESULT RunWarm(ID3D12Device& device, const fs::path& directory, const PipelineCacheHeader& scope,
    std::uint32_t* counters, ComPtr<ID3D12RootSignature>& root, ComPtr<ID3D12PipelineState>& pso)
{
    WarmComputeSession session;
    HRESULT hr = OpenWarmCompute(device, directory, scope, counters, session);
    if (hr != S_OK) return hr;
    auto& prepared = session.prepared;
    const auto desc = prepared.MakeDesc();
    bool dedup = false;
    ++counters[LibraryLoadCalls];
    hr = session.library->TryLoadComputeWithFingerprint(prepared.cacheKey.c_str(), desc,
        prepared.descFingerprint, IID_PPV_ARGS(pso.GetAddressOf()), &dedup);
    counters[LoadHr] = static_cast<std::uint32_t>(hr);
    counters[FromDedup] = dedup ? 1u : 0u;
    if (hr == S_FALSE || hr == E_INVALIDARG) return S_FALSE; // Raw HRESULT retained; no cold fallback.
    if (hr != S_OK || !pso || dedup) return FAILED(hr) ? hr : E_FAIL;
    root = std::move(prepared.rootSignature);
    return S_OK;
}

HRESULT Run(ID3D12Device& device, const fs::path& directory, std::uint32_t mode,
            std::uint32_t* counters, ComPtr<ID3D12RootSignature>& root,
            ComPtr<ID3D12PipelineState>& pso)
{
    if (!OwnedPath(directory)) return E_INVALIDARG;
    const auto adapter = QueryStablePipelineAdapterIdentity(device.GetAdapterLuid());
    if (!adapter.hasHardwareIds || !adapter.vendorId || !adapter.driverVersion ||
        !adapter.moduleContentHash) return DXGI_ERROR_UNSUPPORTED;
    const auto scope = MakeStablePipelineCacheHeader(adapter, adapter.driverVersion);
    return mode == kColdStore ? RunCold(device, directory, scope, counters, root, pso)
                              : RunWarm(device, directory, scope, counters, root, pso);
}

// Test callbacks apply only to this read-only owned session. The driver
// returns with all its calls joined; no process-wide session/lock or exportable
// native library handle is introduced.
using OverlapObserve = void (WINAPI *)(void*, std::uint32_t, HRESULT) noexcept;
using OverlapRequest = HRESULT (WINAPI *)(void*, ID3D12PipelineState**, BOOL*, OverlapObserve, void*) noexcept;
using OverlapTrim = HRESULT (WINAPI *)(void*, std::uint32_t*, std::uint32_t*) noexcept;
using OverlapDriver = HRESULT (WINAPI *)(void*, void*, ID3D12Device*, ID3D12RootSignature*,
    const std::uint32_t*, OverlapRequest, OverlapTrim) noexcept;

struct OverlapObserverContext {
    OverlapObserve observe;
    void* opaque;
};

void CallOverlapObserver(void* opaque, OwnedSnapshotLoadPhase phase, HRESULT status) noexcept
{
    const auto& context = *static_cast<const OverlapObserverContext*>(opaque);
    std::uint32_t tag = 0;
    switch (phase) {
    case OwnedSnapshotLoadPhase::NameContended: tag = 1; break;
    case OwnedSnapshotLoadPhase::BeforeNativeLoad: tag = 2; break;
    case OwnedSnapshotLoadPhase::AfterNativeLoad: tag = 3; break;
    }
    if (tag) context.observe(context.opaque, tag, status);
}

HRESULT WINAPI RequestOverlapPso(void* opaque, ID3D12PipelineState** out, BOOL* fromDedup,
    OverlapObserve observe, void* observerContext) noexcept
{
    if (out) *out = nullptr;
    if (fromDedup) *fromDedup = FALSE;
    if (!opaque || !out || !fromDedup || !observe) return E_INVALIDARG;
    auto& session = *static_cast<WarmComputeSession*>(opaque);
    const auto& prepared = session.prepared;
    const auto desc = prepared.MakeDesc();
    OverlapObserverContext context{observe, observerContext};
    bool dedup = false;
    const HRESULT hr = TryLoadOwnedReadOnlyComputeObserved(*session.library,
        prepared.cacheKey.c_str(), desc, prepared.descFingerprint, out, &dedup,
        CallOverlapObserver, &context);
    *fromDedup = dedup ? TRUE : FALSE;
    return hr;
}

HRESULT WINAPI TrimOverlapSession(void* opaque, std::uint32_t* nativeLibraries, std::uint32_t* dedupLive) noexcept
{
    if (!opaque || !nativeLibraries || !dedupLive) return E_INVALIDARG;
    auto& session = *static_cast<WarmComputeSession*>(opaque);
    session.library->TrimIdleState(true);
    const auto state = session.library->Telemetry();
    if (state.activeDedupEntries > UINT32_MAX) return E_FAIL;
    *nativeLibraries = state.materializedLibraryShardCount;
    *dedupLive = static_cast<std::uint32_t>(state.activeDedupEntries);
    return S_OK;
}

} // namespace
} // namespace pc_compat::translated_shader_cache::owned_cpp_compute

extern "C" __declspec(dllexport) HRESULT WINAPI BoxPcXsRunComputeCacheOverlapV1(
    ID3D12Device* device, const wchar_t* directory,
    pc_compat::translated_shader_cache::owned_cpp_compute::OverlapDriver driver, void* caller) noexcept
try {
    using namespace pc_compat::translated_shader_cache;
    using namespace pc_compat::translated_shader_cache::owned_cpp_compute;
    if (!device || !directory || !driver || !OwnedPath(fs::path(directory))) return E_INVALIDARG;
    const auto adapter = QueryStablePipelineAdapterIdentity(device->GetAdapterLuid());
    if (!adapter.hasHardwareIds || !adapter.vendorId || !adapter.driverVersion ||
        !adapter.moduleContentHash) return DXGI_ERROR_UNSUPPORTED;
    WarmComputeSession session;
    std::uint32_t counters[Count]{};
    const HRESULT hr = OpenWarmCompute(*device, fs::path(directory),
        MakeStablePipelineCacheHeader(adapter, adapter.driverVersion), counters, session);
    if (hr != S_OK) return hr;
    // The outer record reader's scope has ended; the one prepared root,
    // cache-key/fingerprint, and retained native snapshot are shared here.
    return driver(caller, &session, device, session.prepared.rootSignature.Get(),
        counters, RequestOverlapPso, TrimOverlapSession);
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
catch (...) { return E_FAIL; }

extern "C" __declspec(dllexport) HRESULT WINAPI BoxPcXsRunOwnedCppComputePilotV1(
    ID3D12Device* device, const wchar_t* directory, std::uint32_t mode,
    std::uint32_t* counts, std::uint32_t countCapacity,
    ID3D12RootSignature** outRoot, ID3D12PipelineState** outPso) noexcept
try {
    using namespace pc_compat::translated_shader_cache::owned_cpp_compute;
    if (outRoot) *outRoot = nullptr;
    if (outPso) *outPso = nullptr;
    if (!counts || countCapacity < Count) return E_INVALIDARG;
    std::fill_n(counts, Count, 0u);
    std::fill(counts + RecipeHr, counts + Count, static_cast<std::uint32_t>(E_NOTIMPL));
    if (!device || !directory || !outRoot || !outPso || (mode != kColdStore && mode != kWarmOnly))
        return E_INVALIDARG;

    // Keep temporaries private until the complete cold/warm contract succeeded.
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    const HRESULT hr = Run(*device, fs::path(directory), mode, counts, root, pso);
    if (hr == S_OK) {
        *outRoot = root.Detach();
        *outPso = pso.Detach();
    }
    return hr;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
catch (...) { return E_FAIL; }

#endif
