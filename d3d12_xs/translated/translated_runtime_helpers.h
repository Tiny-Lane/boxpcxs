#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "../../common/pc_compat_hash.h"

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace pc_compat::translated_detail {

inline std::atomic<int>& TranslatedEnvCacheBypassOverrideStorage() noexcept
{
    // -1 = unset (follow startup PC_COMPAT_D3D12_DYNAMIC_CONFIG),
    //  0 = force cached, 1 = force uncached/dynamic.
    static std::atomic<int> s_override{-1};
    return s_override;
}

inline void SetTranslatedEnvCacheBypassOverride(std::optional<bool> bypass) noexcept
{
    TranslatedEnvCacheBypassOverrideStorage().store(
        bypass.has_value() ? (*bypass ? 1 : 0) : -1,
        std::memory_order_release);
}

[[nodiscard]] inline bool ShouldBypassTranslatedEnvCache() noexcept
{
    const int forced = TranslatedEnvCacheBypassOverrideStorage().load(std::memory_order_acquire);
    if (forced >= 0) {
        return forced != 0;
    }
    // Cache env lookups uniformly across all processes (zero exe-name branching).
    // Callers requiring mid-process env toggles opt in explicitly via
    // SetTranslatedEnvCacheBypassOverride(true) or startup PC_COMPAT_D3D12_DYNAMIC_CONFIG=1.
    static const bool s_dynamicConfig = []() noexcept -> bool {
        wchar_t value[2]{};
        return ::GetEnvironmentVariableW(L"PC_COMPAT_D3D12_DYNAMIC_CONFIG", value, 2u) == 1u &&
               value[0] == L'1';
    }();
    return s_dynamicConfig;
}

class ScopedTranslatedDynamicEnvConfig {
public:
    explicit ScopedTranslatedDynamicEnvConfig(bool bypass = true) noexcept
        : prev_(TranslatedEnvCacheBypassOverrideStorage().exchange(
              bypass ? 1 : 0, std::memory_order_acq_rel))
    {
    }
    ScopedTranslatedDynamicEnvConfig(const ScopedTranslatedDynamicEnvConfig&) = delete;
    ScopedTranslatedDynamicEnvConfig& operator=(const ScopedTranslatedDynamicEnvConfig&) = delete;
    ~ScopedTranslatedDynamicEnvConfig() noexcept
    {
        TranslatedEnvCacheBypassOverrideStorage().store(prev_, std::memory_order_release);
    }

private:
    int prev_ = -1;
};

[[nodiscard]] inline HRESULT LoadPinnedSystem32Module(
    const wchar_t* suffix,
    size_t suffixCharsWithNull,
    HMODULE& outModule) noexcept
{
    outModule = nullptr;
    wchar_t path[MAX_PATH]{};
    const UINT dirLen = GetSystemDirectoryW(path, MAX_PATH);
    if (dirLen == 0u || dirLen + suffixCharsWithNull > MAX_PATH) {
        return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
    }
    std::memcpy(path + dirLen, suffix, suffixCharsWithNull * sizeof(wchar_t));
    HMODULE loaded = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!loaded) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(loaded),
            &pinned)) {
        const HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        FreeLibrary(loaded);
        return hr;
    }
    FreeLibrary(loaded);
    outModule = pinned;
    return S_OK;
}

struct SystemCompilerProc {
    HRESULT status = E_FAIL;
    decltype(&D3DCompile) compile = nullptr;
};

[[nodiscard]] inline const SystemCompilerProc& GetSystemD3DCompiler() noexcept
{
    static const SystemCompilerProc kProc = []() noexcept -> SystemCompilerProc {
        SystemCompilerProc proc{};
        constexpr wchar_t kSuffix[] = L"\\d3dcompiler_47.dll";
        HMODULE mod = nullptr;
        proc.status = LoadPinnedSystem32Module(kSuffix, std::size(kSuffix), mod);
        if (FAILED(proc.status)) {
            return proc;
        }
        proc.compile = std::bit_cast<decltype(&D3DCompile)>(GetProcAddress(mod, "D3DCompile"));
        proc.status = proc.compile ? S_OK : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        return proc;
    }();
    return kProc;
}

struct SystemD3D12SerializeProc {
    HRESULT status = E_FAIL;
    PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serializeV1 = nullptr;
    PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serializeVersioned = nullptr;
};

[[nodiscard]] inline const SystemD3D12SerializeProc& GetSystemD3D12Serialize() noexcept
{
    static const SystemD3D12SerializeProc kProc = []() noexcept -> SystemD3D12SerializeProc {
        SystemD3D12SerializeProc proc{};
        constexpr wchar_t kSuffix[] = L"\\d3d12.dll";
        HMODULE mod = nullptr;
        proc.status = LoadPinnedSystem32Module(kSuffix, std::size(kSuffix), mod);
        if (FAILED(proc.status)) {
            return proc;
        }
        proc.serializeV1 = std::bit_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
            GetProcAddress(mod, "D3D12SerializeRootSignature"));
        proc.serializeVersioned = std::bit_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
            GetProcAddress(mod, "D3D12SerializeVersionedRootSignature"));
        proc.status = (proc.serializeV1 || proc.serializeVersioned)
            ? S_OK
            : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        return proc;
    }();
    return kProc;
}

// Dynamically calls System32 d3d12.dll!D3D12SerializeVersionedRootSignature
// (zero static d3d12.lib import, zero recursion into d3d12_xs.dll).
[[nodiscard]] inline HRESULT SerializeVersionedRootSignatureSystem32(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc,
    ID3DBlob** blob,
    ID3DBlob** errorBlob) noexcept
{
    if (!blob) {
        return E_POINTER;
    }
    *blob = nullptr;
    if (errorBlob) {
        *errorBlob = nullptr;
    }
    const auto& proc = GetSystemD3D12Serialize();
    if (!proc.serializeVersioned) {
        return FAILED(proc.status) ? proc.status : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    }
    return proc.serializeVersioned(desc, blob, errorBlob);
}

[[nodiscard]] inline HRESULT CreateDefaultBuffer(
    ID3D12Device* device,
    UINT64 bytes,
    bool allowUav,
    Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1u;
    heap.VisibleNodeMask = 1u;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.SampleDesc.Count = 1u;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = allowUav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;

    return device->CreateCommittedResource(
        &heap,
        D3D12_HEAP_FLAG_NONE,
        &desc,
        D3D12_RESOURCE_STATE_COMMON,
        nullptr,
        IID_PPV_ARGS(out.ReleaseAndGetAddressOf()));
}

[[nodiscard]] inline D3D12_RESOURCE_BARRIER MakeTransitionBarrier(
    ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

[[nodiscard]] inline D3D12_RESOURCE_BARRIER MakeUavBarrier(ID3D12Resource* resource) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = resource;
    return barrier;
}

namespace dxbc_cache_detail {

struct InternalDxbcCacheHeader {
    uint32_t magic;
    uint32_t version;
    uint64_t keyHashLo;
    uint64_t keyHashHi;
    uint32_t bytecodeSize;
    uint32_t reserved;
    uint64_t payloadChecksum;
};
static_assert(sizeof(InternalDxbcCacheHeader) == 40u);

inline constexpr uint32_t kInternalDxbcCacheMagic = 0x43495842u; // "BXIC"
inline constexpr uint32_t kInternalDxbcCacheVersion = 1u;
inline constexpr uint32_t kInternalDxbcMaxBytes = 4u * 1024u * 1024u;

inline void ComputeInternalDxbcKey(
    const char* source,
    size_t sourceLen,
    const char* entryPoint,
    const char* target,
    UINT compileFlags,
    const D3D_SHADER_MACRO* defines,
    uint64_t& outLo,
    uint64_t& outHi) noexcept
{
    const auto mix = [&](const void* ptr, size_t len) noexcept {
        outLo = pc_compat::hash::Fnv1a64Update(outLo, ptr, len, pc_compat::hash::kFnv1a64Prime);
        outHi = pc_compat::hash::Fnv1a64Update(outHi, ptr, len, pc_compat::hash::kAltFnv1a64Prime);
    };
    outLo = pc_compat::hash::kFnv1a64OffsetBasis;
    outHi = pc_compat::hash::kAltFnv1a64OffsetBasis;
    mix(source, sourceLen);
    mix(entryPoint, std::strlen(entryPoint) + 1u);
    mix(target, std::strlen(target) + 1u);
    mix(&compileFlags, sizeof(compileFlags));
    if (defines) {
        for (const D3D_SHADER_MACRO* m = defines; m->Name != nullptr; ++m) {
            mix(m->Name, std::strlen(m->Name) + 1u);
            if (m->Definition) {
                mix(m->Definition, std::strlen(m->Definition) + 1u);
            } else {
                const uint8_t zero = 0u;
                mix(&zero, sizeof(zero));
            }
        }
    }
}

inline bool IsCurrentProcessTestExe() noexcept
{
    wchar_t exePath[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len < 9u || len >= MAX_PATH) {
        return false;
    }
    return _wcsicmp(exePath + (len - 9u), L"_test.exe") == 0;
}

inline bool EnsureDirectoryTree(const std::wstring& dir) noexcept
{
    if (dir.empty()) {
        return false;
    }
    if (CreateDirectoryW(dir.c_str(), nullptr) != FALSE || GetLastError() == ERROR_ALREADY_EXISTS) {
        return true;
    }
    size_t pos = 0u;
    if (dir.size() >= 3u && dir[1] == L':' && (dir[2] == L'\\' || dir[2] == L'/')) {
        pos = 3u;
    }
    while (pos < dir.size()) {
        const size_t slash = dir.find_first_of(L"\\/", pos);
        const std::wstring prefix = (slash == std::wstring::npos) ? dir : dir.substr(0u, slash);
        if (!prefix.empty()) {
            if (CreateDirectoryW(prefix.c_str(), nullptr) == FALSE) {
                const DWORD err = GetLastError();
                if (err != ERROR_ALREADY_EXISTS && err != ERROR_ACCESS_DENIED) {
                    return false;
                }
            }
        }
        if (slash == std::wstring::npos) {
            break;
        }
        pos = slash + 1u;
    }
    const DWORD attrs = GetFileAttributesW(dir.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u;
}

inline bool ResolveInternalDxbcCacheDir(std::wstring& outDir) noexcept
{
    try {
        wchar_t buf[2048]{};
        const auto tryEnv = [&](const wchar_t* name, const wchar_t* suffix) -> bool {
            const DWORD len = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
            if (len == 0u || len >= std::size(buf)) {
                return false;
            }
            outDir.assign(buf, len);
            while (!outDir.empty() && (outDir.back() == L'\\' || outDir.back() == L'/')) {
                outDir.pop_back();
            }
            if (outDir.empty()) {
                return false;
            }
            outDir.append(suffix);
            return true;
        };
        if (tryEnv(L"PC_COMPAT_D3D12_PSO_CACHE_DIR", L"\\internal_dxbc_v1")) {
            return true;
        }
        if (tryEnv(L"PC_COMPAT_D3D12_SHADER_CACHE_DIR", L"\\internal_dxbc_v1")) {
            return true;
        }
        if (!IsCurrentProcessTestExe() &&
            tryEnv(L"LOCALAPPDATA", L"\\BoxPCXS\\internal_dxbc_v1")) {
            return true;
        }
    } catch (...) {
    }
    outDir.clear();
    return false;
}

inline bool BuildInternalDxbcCachePath(
    const char* cachePrefix,
    uint64_t keyHashLo,
    std::wstring& outDir,
    std::wstring& outFile) noexcept
{
    try {
        if (!ResolveInternalDxbcCacheDir(outDir)) {
            return false;
        }
        std::wstring prefix;
        if (cachePrefix && *cachePrefix) {
            for (const char* p = cachePrefix; *p != '\0' && prefix.size() < 48u; ++p) {
                const unsigned char c = static_cast<unsigned char>(*p);
                const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9') || c == '_' || c == '-';
                prefix.push_back(ok ? static_cast<wchar_t>(c) : L'_');
            }
        }
        if (prefix.empty()) {
            prefix = L"shader";
        }
        wchar_t suffix[32]{};
        std::swprintf(suffix, std::size(suffix), L"_%016llx.dxbc",
                      static_cast<unsigned long long>(keyHashLo));
        outFile = outDir + L"\\" + prefix + suffix;
        return true;
    } catch (...) {
        outDir.clear();
        outFile.clear();
        return false;
    }
}

inline bool TryLoadInternalDxbcFromDisk(
    const std::wstring& path,
    uint64_t keyHashLo,
    uint64_t keyHashHi,
    std::vector<uint8_t>& outBytecode) noexcept
{
    if (path.empty()) {
        return false;
    }
    HANDLE fh = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (fh == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER fileSize{};
    if (GetFileSizeEx(fh, &fileSize) == FALSE ||
        fileSize.QuadPart < static_cast<LONGLONG>(sizeof(InternalDxbcCacheHeader) + 32u) ||
        fileSize.QuadPart > static_cast<LONGLONG>(sizeof(InternalDxbcCacheHeader) + kInternalDxbcMaxBytes)) {
        CloseHandle(fh);
        return false;
    }
    InternalDxbcCacheHeader hdr{};
    DWORD readBytes = 0u;
    if (ReadFile(fh, &hdr, static_cast<DWORD>(sizeof(hdr)), &readBytes, nullptr) == FALSE ||
        readBytes != sizeof(hdr)) {
        CloseHandle(fh);
        return false;
    }
    const uint64_t expectedPayloadBytes =
        static_cast<uint64_t>(fileSize.QuadPart) - sizeof(InternalDxbcCacheHeader);
    if (hdr.magic != kInternalDxbcCacheMagic ||
        hdr.version != kInternalDxbcCacheVersion ||
        hdr.reserved != 0u ||
        hdr.keyHashLo != keyHashLo ||
        hdr.keyHashHi != keyHashHi ||
        hdr.bytecodeSize != expectedPayloadBytes ||
        hdr.bytecodeSize < 32u ||
        hdr.bytecodeSize > kInternalDxbcMaxBytes) {
        CloseHandle(fh);
        return false;
    }
    std::vector<uint8_t> payload;
    try {
        payload.resize(hdr.bytecodeSize);
    } catch (...) {
        CloseHandle(fh);
        return false;
    }
    DWORD payloadRead = 0u;
    if (ReadFile(fh, payload.data(), hdr.bytecodeSize, &payloadRead, nullptr) == FALSE ||
        payloadRead != hdr.bytecodeSize) {
        CloseHandle(fh);
        return false;
    }
    CloseHandle(fh);
    if (std::memcmp(payload.data(), "DXBC", 4u) != 0) {
        return false;
    }
    if (pc_compat::hash::Fnv1a64Bytes(payload.data(), payload.size()) != hdr.payloadChecksum) {
        return false;
    }
    outBytecode.swap(payload);
    return true;
}

inline void SaveInternalDxbcToDisk(
    const std::wstring& dir,
    const std::wstring& path,
    uint64_t keyHashLo,
    uint64_t keyHashHi,
    const std::vector<uint8_t>& bytecode) noexcept
{
    if (dir.empty() || path.empty() || bytecode.size() < 32u || bytecode.size() > kInternalDxbcMaxBytes) {
        return;
    }
    if (!EnsureDirectoryTree(dir)) {
        return;
    }
    try {
        wchar_t suffix[48]{};
        std::swprintf(suffix, std::size(suffix), L".tmp.%lu.%lu",
                      static_cast<unsigned long>(GetCurrentProcessId()),
                      static_cast<unsigned long>(GetCurrentThreadId()));
        const std::wstring tmpPath = path + suffix;
        HANDLE fh = CreateFileW(
            tmpPath.c_str(),
            GENERIC_WRITE,
            0u,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (fh == INVALID_HANDLE_VALUE) {
            return;
        }
        InternalDxbcCacheHeader hdr{};
        hdr.magic = kInternalDxbcCacheMagic;
        hdr.version = kInternalDxbcCacheVersion;
        hdr.keyHashLo = keyHashLo;
        hdr.keyHashHi = keyHashHi;
        hdr.bytecodeSize = static_cast<uint32_t>(bytecode.size());
        hdr.reserved = 0u;
        hdr.payloadChecksum = pc_compat::hash::Fnv1a64Bytes(bytecode.data(), bytecode.size());
        DWORD written = 0u;
        const bool ok =
            WriteFile(fh, &hdr, static_cast<DWORD>(sizeof(hdr)), &written, nullptr) != FALSE &&
            written == sizeof(hdr) &&
            WriteFile(fh, bytecode.data(), hdr.bytecodeSize, &written, nullptr) != FALSE &&
            written == hdr.bytecodeSize;
        CloseHandle(fh);
        if (!ok || MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) == FALSE) {
            DeleteFileW(tmpPath.c_str());
        }
    } catch (...) {
    }
}

struct MemDxbcEntry {
    uint64_t keyHashLo = 0ull;
    uint64_t keyHashHi = 0ull;
    std::vector<uint8_t> bytecode;
};

struct MemDxbcCache {
    std::mutex mutex;
    std::vector<MemDxbcEntry> entries;
};

inline MemDxbcCache& GetMemDxbcCache() noexcept
{
    static MemDxbcCache s_cache;
    return s_cache;
}

} // namespace dxbc_cache_detail

// Shared validated in-memory + disk DXBC cache for internal BoxPCXS HLSL passes.
// Avoids loading d3dcompiler_47.dll on warm runs while preserving zero static
// d3dcompiler.lib imports.
[[nodiscard]] inline bool CompileOrLoadCachedDxbc(
    const char* cachePrefix,
    const char* source,
    size_t sourceLen,
    const char* entryPoint,
    const char* target,
    UINT compileFlags,
    const D3D_SHADER_MACRO* defines,
    std::vector<uint8_t>& outBytecode,
    std::string* outError = nullptr) noexcept
{
    outBytecode.clear();
    if (outError) {
        outError->clear();
    }
    if (!source || sourceLen == 0u || !entryPoint || !target) {
        if (outError) {
            try {
                *outError = "invalid shader compile arguments";
            } catch (...) {
            }
        }
        return false;
    }

    uint64_t keyHashLo = 0ull;
    uint64_t keyHashHi = 0ull;
    dxbc_cache_detail::ComputeInternalDxbcKey(
        source, sourceLen, entryPoint, target, compileFlags, defines, keyHashLo, keyHashHi);

    auto& memCache = dxbc_cache_detail::GetMemDxbcCache();
    {
        std::lock_guard<std::mutex> lock(memCache.mutex);
        for (const auto& entry : memCache.entries) {
            if (entry.keyHashLo == keyHashLo && entry.keyHashHi == keyHashHi) {
                try {
                    outBytecode = entry.bytecode;
                    return !outBytecode.empty();
                } catch (...) {
                    outBytecode.clear();
                    return false;
                }
            }
        }
    }

    std::wstring cacheDir;
    std::wstring cacheFile;
    const bool hasCachePath =
        dxbc_cache_detail::BuildInternalDxbcCachePath(cachePrefix, keyHashLo, cacheDir, cacheFile);
    const bool loadedFromDisk =
        hasCachePath &&
        dxbc_cache_detail::TryLoadInternalDxbcFromDisk(cacheFile, keyHashLo, keyHashHi, outBytecode);

    if (!loadedFromDisk) {
        const auto& compiler = GetSystemD3DCompiler();
        if (FAILED(compiler.status) || !compiler.compile) {
            if (outError) {
                try {
                    *outError = "d3dcompiler_47.dll unavailable";
                } catch (...) {
                }
            }
            return false;
        }
        Microsoft::WRL::ComPtr<ID3DBlob> code;
        Microsoft::WRL::ComPtr<ID3DBlob> errors;
        const char* sourceName = (cachePrefix && *cachePrefix) ? cachePrefix : "internal.hlsl";
        const HRESULT hr = compiler.compile(
            source,
            sourceLen,
            sourceName,
            defines,
            nullptr,
            entryPoint,
            target,
            compileFlags,
            0u,
            code.GetAddressOf(),
            errors.GetAddressOf());
        if (FAILED(hr) || !code || code->GetBufferSize() == 0u) {
            if (errors && errors->GetBufferPointer() && errors->GetBufferSize() > 0u) {
                const auto* errText = static_cast<const char*>(errors->GetBufferPointer());
                OutputDebugStringA(errText);
                if (outError) {
                    try {
                        outError->assign(errText, errors->GetBufferSize());
                    } catch (...) {
                    }
                }
            }
            return false;
        }
        try {
            const auto* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
            outBytecode.assign(bytes, bytes + code->GetBufferSize());
        } catch (...) {
            outBytecode.clear();
            return false;
        }
        if (hasCachePath) {
            dxbc_cache_detail::SaveInternalDxbcToDisk(
                cacheDir, cacheFile, keyHashLo, keyHashHi, outBytecode);
        }
    }

    try {
        std::lock_guard<std::mutex> lock(memCache.mutex);
        bool exists = false;
        for (const auto& entry : memCache.entries) {
            if (entry.keyHashLo == keyHashLo && entry.keyHashHi == keyHashHi) {
                exists = true;
                break;
            }
        }
        if (!exists && memCache.entries.size() < 64u) {
            memCache.entries.push_back(dxbc_cache_detail::MemDxbcEntry{keyHashLo, keyHashHi, outBytecode});
        }
    } catch (...) {
    }
    return !outBytecode.empty();
}

} // namespace pc_compat::translated_detail
