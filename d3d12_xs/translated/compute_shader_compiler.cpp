#include "compute_shader_compiler.h"

#include "common/sha256.h"

#include <d3d12.h>
#include <d3d12shader.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <cwchar>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pc_compat::translated_shader_cache::owned_cpp_compute {
namespace {

using Microsoft::WRL::ComPtr;
// Large register programs can produce more than 1 MiB of DXIL even
// without debug data. Bound both SDK outputs before copying either one.
constexpr std::size_t kMaxDxilBytes = 2u * 1024u * 1024u;
constexpr LONGLONG kMaxSdkFileBytes = 32LL * 1024LL * 1024LL;
// Keep trusted SDK pairs in descending preference order. Never select an
// unregistered installation just because its directory sorts last.
struct KnownSdkVersion final {
    std::wstring_view version;
    std::string_view compilerHash;
    std::string_view validatorHash;
};
constexpr std::array<KnownSdkVersion, 1> kKnownSdkVersions{{
    {L"10.0.28000.0",
     "75c83916fcdfd7cb557af2b2a30d30c50cc182967fb0e3b6a3797fa635943722",
     "530c200f4d2e626eb0f35bd37561aa41360a1fe7ef4e18326d98d0fd3c45abd6"},
}};

struct ResolvedSdkPair final {
    std::wstring compilerPath;
    std::wstring validatorPath;
    std::wstring version;
    std::string_view compilerHash{};
    std::string_view validatorHash{};
    std::wstring_view source = L"unresolved";
};

const KnownSdkVersion* FindKnownSdkVersion(std::wstring_view version) noexcept
{
    if (version.empty()) return nullptr;
    for (const auto& known : kKnownSdkVersions) {
        if (known.version == version) return &known;
    }
    return nullptr;
}

std::wstring WidenAscii(std::string_view text)
{
    std::wstring out;
    out.reserve(text.size());
    for (const char c : text) out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    return out;
}

std::wstring_view DisplayOr(std::wstring_view value, std::wstring_view fallback) noexcept
{
    return value.empty() ? fallback : value;
}

std::wstring JoinPath(std::wstring_view root, std::wstring_view tail)
{
    while (!root.empty() && (root.back() == L'\\' || root.back() == L'/')) root.remove_suffix(1);
    std::wstring out(root);
    out.append(tail);
    return out;
}

bool IsDirectoryPath(const std::wstring& path) noexcept
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool IsExistingFile(const std::wstring& path) noexcept
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring ReadEnvironmentPath(const wchar_t* name)
{
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0u);
    if (required == 0) return {};
    std::wstring value(required, L'\0');
    const DWORD length = GetEnvironmentVariableW(name, value.data(), required);
    if (length == 0 || length >= required) return {};
    value.resize(length);
    return value;
}

// The version is recoverable only from a ...\<version>\x64\<file> layout.
// Any other layout yields no version and therefore no trusted hash.
std::wstring SdkVersionFromPath(std::wstring_view path)
{
    const auto fileSep = path.find_last_of(L"\\/");
    if (fileSep == std::wstring_view::npos || fileSep == 0) return {};
    const auto archPath = path.substr(0, fileSep);
    const auto archSep = archPath.find_last_of(L"\\/");
    if (archSep == std::wstring_view::npos || archSep == 0) return {};
    const auto arch = archPath.substr(archSep + 1);
    if (arch.size() != 3 || (arch[0] != L'x' && arch[0] != L'X') || arch[1] != L'6' ||
        arch[2] != L'4')
        return {};
    const auto versionPath = archPath.substr(0, archSep);
    const auto versionSep = versionPath.find_last_of(L"\\/");
    const auto version = versionSep == std::wstring_view::npos
                             ? versionPath
                             : versionPath.substr(versionSep + 1);
    return std::wstring(version);
}

// Read-only KitsRoot10 lookup following tools/Import-VsDevEnv.ps1. The
// Reg* functions are resolved dynamically, as in d3d12_xs_runtime.cpp, so
// this translation unit adds no advapi32 import to d3d12_xs.dll.
std::wstring ReadKitsRoot10()
{
    // RegGetValue expands REG_EXPAND_SZ and guarantees termination.
    using GetValue = decltype(&RegGetValueW);
    GetValue get = nullptr;
    for (const auto* module : {L"KernelBase.dll", L"advapi32.dll"}) {
        if (const auto handle = GetModuleHandleW(module))
            get = std::bit_cast<GetValue>(GetProcAddress(handle, "RegGetValueW"));
        if (get) break;
    }
    if (!get) return {};
    constexpr std::array<const wchar_t*, 2> roots{
        L"SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots",
        L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows Kits\\Installed Roots",
    };
    for (const wchar_t* subKey : roots) {
        constexpr DWORD flags = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ;
        DWORD bytes = 0;
        if (get(HKEY_LOCAL_MACHINE, subKey, L"KitsRoot10", flags, nullptr, nullptr, &bytes) ||
            bytes < sizeof(wchar_t) || bytes % sizeof(wchar_t)) continue;
        std::wstring root(bytes / sizeof(wchar_t), L'\0');
        if (get(HKEY_LOCAL_MACHINE, subKey, L"KitsRoot10", flags, nullptr, root.data(), &bytes))
            continue;
        root.resize(std::wcslen(root.c_str()));
        if (!root.empty() && IsDirectoryPath(root)) return root;
    }
    return {};
}

void LogResolvedSdkPair(const ResolvedSdkPair& pair) noexcept
{
    try {
        std::wstring message = L"pc_compat DXC SDK resolved: source=";
        message.append(pair.source);
        message += L" version=";
        message.append(DisplayOr(pair.version, L"<underivable>"));
        message += L" compiler=";
        message.append(DisplayOr(pair.compilerPath, L"<empty>"));
        message += L" validator=";
        message.append(DisplayOr(pair.validatorPath, L"<empty>"));
        message += L" expectedCompilerHash=";
        if (pair.compilerHash.empty()) {
            message += L"<unregistered>";
        } else {
            message += WidenAscii(pair.compilerHash);
        }
        message += L" expectedValidatorHash=";
        if (pair.validatorHash.empty()) {
            message += L"<unregistered>";
        } else {
            message += WidenAscii(pair.validatorHash);
        }
        message.push_back(L'\n');
        OutputDebugStringW(message.c_str());
    } catch (...) {
    }
}

ResolvedSdkPair ResolveSdkPair()
{
    const auto assignKnownHashes = [](ResolvedSdkPair& pair) {
        if (const KnownSdkVersion* known = FindKnownSdkVersion(pair.version)) {
            pair.compilerHash = known->compilerHash;
            pair.validatorHash = known->validatorHash;
        }
    };

    ResolvedSdkPair pair;
    pair.compilerPath = ReadEnvironmentPath(L"PC_COMPAT_DXCOMPILER_DLL");
    pair.validatorPath = ReadEnvironmentPath(L"PC_COMPAT_DXIL_DLL");
    if (!pair.compilerPath.empty() || !pair.validatorPath.empty()) {
        pair.source = L"environment PC_COMPAT_DXCOMPILER_DLL+PC_COMPAT_DXIL_DLL";
        const std::wstring compilerVersion = SdkVersionFromPath(pair.compilerPath);
        const std::wstring validatorVersion = SdkVersionFromPath(pair.validatorPath);
        if (!compilerVersion.empty() && compilerVersion == validatorVersion) {
            pair.version = compilerVersion;
            assignKnownHashes(pair);
        }
        LogResolvedSdkPair(pair);
        return pair;
    }

    // Probe only approved pairs. A registry root containing an unrelated
    // SDK must not hide a verified installation in ProgramFiles(x86).
    const auto resolveRoot = [&](const std::wstring& root, std::wstring_view source) {
        if (root.empty()) return false;
        for (const auto& known : kKnownSdkVersions) {
            auto dir = JoinPath(root, L"\\bin\\");
            dir.append(known.version).append(L"\\x64\\");
            auto compiler = dir + L"dxcompiler.dll";
            auto validator = dir + L"dxil.dll";
            if (!IsExistingFile(compiler) || !IsExistingFile(validator)) continue;
            pair = {std::move(compiler), std::move(validator), std::wstring(known.version),
                    known.compilerHash, known.validatorHash, source};
            return true;
        }
        return false;
    };
    if (!resolveRoot(ReadKitsRoot10(), L"KitsRoot10")) {
        const auto base = ReadEnvironmentPath(L"ProgramFiles(x86)");
        if (!base.empty()) resolveRoot(JoinPath(base, L"\\Windows Kits\\10"), L"ProgramFiles(x86)");
    }
    LogResolvedSdkPair(pair);
    return pair;
}

HRESULT LastErrorOrFail() noexcept
{
    const auto code = GetLastError();
    return code ? HRESULT_FROM_WIN32(code) : E_FAIL;
}

HRESULT FailureOrFail(HRESULT hr) noexcept { return FAILED(hr) ? hr : E_FAIL; }

// Keep the verified file read-only until the runtime unloads. Reopening the
// exact file ID then avoids rehashing both SDK binaries for every variant.
// No HMODULE or DXC interface is destroyed under the loader lock.
struct VerifiedSdkFile final {
    const wchar_t* path;
    std::string_view expectedHash;
    std::mutex mutex;
    HANDLE pinned = INVALID_HANDLE_VALUE;
    FILE_ID_INFO identity{};
    ~VerifiedSdkFile() { if (pinned != INVALID_HANDLE_VALUE) CloseHandle(pinned); }

    HRESULT Verify() noexcept
    {
        HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE) return LastErrorOrFail();
        struct CloseFile {
            HANDLE& handle;
            ~CloseFile() { if (handle!=INVALID_HANDLE_VALUE) CloseHandle(handle); }
        } release{file};

        BY_HANDLE_FILE_INFORMATION info{};
        LARGE_INTEGER length{};
        if (!GetFileInformationByHandle(file, &info) || !GetFileSizeEx(file, &length))
            return LastErrorOrFail();
        if ((info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
            GetFileType(file) != FILE_TYPE_DISK || length.QuadPart <= 0 ||
            length.QuadPart > kMaxSdkFileBytes)
            return HRESULT_FROM_WIN32(ERROR_BAD_EXE_FORMAT);

        FILE_ID_INFO id{};
        if (!GetFileInformationByHandleEx(file,FileIdInfo,&id,sizeof(id))) return LastErrorOrFail();
        std::lock_guard lock(mutex);
        if (pinned != INVALID_HANDLE_VALUE) {
            return std::memcmp(&id,&identity,sizeof(id))==0 ? S_OK : HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
        }
        const HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0u, 0u, nullptr);
        if (!mapping) return LastErrorOrFail();
        const void* bytes = MapViewOfFile(mapping, FILE_MAP_READ, 0u, 0u, 0u);
        if (!bytes) {
            const HRESULT hr = LastErrorOrFail();
            CloseHandle(mapping);
            return hr;
        }
        const auto digest = ComputeSha256Array(bytes, static_cast<std::size_t>(length.QuadPart));
        char hex[65]{};
        FormatHexLower(digest, hex);
        UnmapViewOfFile(bytes);
        CloseHandle(mapping);
        if (expectedHash != hex) {
            try {
                std::wstring message = L"pc_compat DXC SDK hash mismatch: path=";
                message += path ? path : L"<null>";
                message += L" expected=";
                if (expectedHash.empty()) {
                    message += L"<unregistered>";
                } else {
                    message += WidenAscii(expectedHash);
                }
                message += L" actual=";
                message += WidenAscii(std::string_view(hex));
                message.push_back(L'\n');
                OutputDebugStringW(message.c_str());
            } catch (...) {
            }
            return HRESULT_FROM_WIN32(ERROR_INVALID_IMAGE_HASH);
        }
        pinned = std::exchange(file,INVALID_HANDLE_VALUE);
        identity = id;
        return S_OK;
    }
};

struct PinnedSdkModule final {
    HMODULE handle = nullptr;
    DxcCreateInstanceProc factory = nullptr;
    ~PinnedSdkModule() { if (handle) FreeLibrary(handle); }
    PinnedSdkModule() = default;
    PinnedSdkModule(const PinnedSdkModule&) = delete;
    PinnedSdkModule& operator=(const PinnedSdkModule&) = delete;

    // Called under the module pair's init lock after verifying the file ID.
    // A failed first load must leave no half-initialized module on retry.
    HRESULT OpenVerified(const VerifiedSdkFile& file) noexcept
    {
        if (handle) return S_OK;
        HMODULE candidate = LoadLibraryExW(file.path, nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!candidate) return LastErrorOrFail();

        wchar_t loaded[MAX_PATH]{};
        const auto count = GetModuleFileNameW(candidate, loaded, MAX_PATH);
        if (!count || count >= MAX_PATH ||
            CompareStringOrdinal(loaded, -1, file.path, -1, TRUE) != CSTR_EQUAL) {
            FreeLibrary(candidate);
            return HRESULT_FROM_WIN32(ERROR_BAD_EXE_FORMAT);
        }
        factory = std::bit_cast<DxcCreateInstanceProc>(GetProcAddress(candidate, "DxcCreateInstance"));
        if (!factory) {
            FreeLibrary(candidate);
            return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        }
        handle = candidate;
        return S_OK;
    }
};

} // namespace

struct NativeCompilerModules final {
    std::mutex init;
    PinnedSdkModule validatorModule, toolsModule;

    HRESULT Open()
    {
        // Recheck both pinned identities per request, including warm loads.
        static const ResolvedSdkPair resolved = ResolveSdkPair();
        if (resolved.compilerPath.empty() || resolved.validatorPath.empty())
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        if (resolved.compilerHash.empty() || resolved.validatorHash.empty())
            return HRESULT_FROM_WIN32(ERROR_INVALID_IMAGE_HASH);
        static VerifiedSdkFile validation{resolved.validatorPath.c_str(),
            resolved.validatorHash};
        static VerifiedSdkFile tools{resolved.compilerPath.c_str(), resolved.compilerHash};
        HRESULT hr = validation.Verify();
        if (hr != S_OK) return hr;
        hr = tools.Verify();
        if (hr != S_OK) return hr;

        std::lock_guard lock(init);
        hr = validatorModule.OpenVerified(validation);
        return hr == S_OK ? toolsModule.OpenVerified(tools) : hr;
    }
};

std::shared_ptr<NativeCompilerModules> AcquireNativeCompilerModules()
{
    // Only a weak owner is static. The last device/job releases the DLLs
    // during normal teardown, never from a static HMODULE destructor.
    static std::mutex mutex;
    static std::weak_ptr<NativeCompilerModules> current;
    std::lock_guard lock(mutex);
    if (auto modules = current.lock()) return modules;
    auto modules = std::make_shared<NativeCompilerModules>();
    current = modules;
    return modules;
}

namespace {

struct ShaderValidationSdk final {
    // Members destruct in reverse order. COM objects must die before modules.
    const std::shared_ptr<NativeCompilerModules> modules = AcquireNativeCompilerModules();
    DxcCreateInstanceProc makeTools = nullptr;
    ComPtr<IDxcValidator> validator;

    HRESULT Open()
    {
        HRESULT hr = modules->Open();
        if (hr != S_OK) return hr;
        makeTools = modules->toolsModule.factory;
        hr = modules->validatorModule.factory(CLSID_DxcValidator, IID_PPV_ARGS(validator.GetAddressOf()));
        return hr == S_OK && validator ? S_OK : FailureOrFail(hr);
    }
};

HRESULT Status(IDxcOperationResult& result) noexcept
{
    HRESULT status = E_FAIL;
    const HRESULT hr = result.GetStatus(&status);
    return FAILED(hr) ? hr : status;
}

std::span<const std::uint8_t> Bytes(IDxcBlob* blob) noexcept
{
    if (!blob || !blob->GetBufferPointer() || blob->GetBufferSize() > kMaxDxilBytes) return {};
    return {static_cast<const std::uint8_t*>(blob->GetBufferPointer()), blob->GetBufferSize()};
}

bool SignedContainer(std::span<const std::uint8_t> bytes) noexcept
{
    // The header alone is not attestation: the independent validator below
    // must accept the complete container and return exactly the same bytes.
    return bytes.size() >= 32u && std::memcmp(bytes.data(), "DXBC", 4u) == 0 &&
        std::any_of(bytes.begin() + 4, bytes.begin() + 20, [](std::uint8_t b) { return b != 0u; });
}

HRESULT ValidateUnchangedContainer(IDxcValidator& validator, IDxcBlob& input,
    std::span<const std::uint8_t> original, ComPtr<IDxcBlob>& checked) noexcept
{
    ComPtr<IDxcOperationResult> validation;
    HRESULT hr = validator.Validate(&input, DxcValidatorFlags_Default, validation.GetAddressOf());
    if (hr != S_OK || !validation) return FailureOrFail(hr);
    hr = Status(*validation.Get());
    if (hr != S_OK) return FailureOrFail(hr);
    hr = validation->GetResult(checked.GetAddressOf());
    const auto validated = Bytes(checked.Get());
    if (hr != S_OK || !SignedContainer(validated) ||
        !std::equal(original.begin(), original.end(), validated.begin(), validated.end()))
        return FailureOrFail(hr);
    return S_OK;
}

#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR)
bool IsSignature(const D3D12_SIGNATURE_PARAMETER_DESC& row, const char* name,
    D3D_NAME systemValue, D3D_REGISTER_COMPONENT_TYPE type, BYTE mask) noexcept
{
    return row.SemanticName && _stricmp(row.SemanticName, name) == 0 &&
        row.SemanticIndex == 0u && row.Stream == 0u && row.SystemValueType == systemValue &&
        row.ComponentType == type && row.Mask == mask && row.MinPrecision == D3D_MIN_PRECISION_DEFAULT;
}

unsigned Reads(const D3D12_SIGNATURE_PARAMETER_DESC& row) noexcept
{
    return static_cast<unsigned>(row.Mask) & static_cast<unsigned>(row.ReadWriteMask);
}

unsigned Writes(const D3D12_SIGNATURE_PARAMETER_DESC& row) noexcept
{
    // Unlike inputs, output ReadWriteMask marks never-written components.
    return static_cast<unsigned>(row.Mask) & ~static_cast<unsigned>(row.ReadWriteMask);
}

HRESULT InspectDepthStage(IDxcUtils& utils, std::span<const std::uint8_t> code,
    bool pixel, D3D12_SIGNATURE_PARAMETER_DESC& position) noexcept
{
    const DxcBuffer source{code.data(), code.size(), 0u};
    ComPtr<ID3D12ShaderReflection> reflection;
    HRESULT hr = utils.CreateReflection(&source, IID_PPV_ARGS(reflection.GetAddressOf()));
    if (hr != S_OK || !reflection) return FailureOrFail(hr);
    D3D12_SHADER_DESC desc{};
    hr = reflection->GetDesc(&desc);
    if (hr != S_OK) return FailureOrFail(hr);
    const auto kind = pixel ? D3D12_SHVER_PIXEL_SHADER : D3D12_SHVER_VERTEX_SHADER;
    if (D3D12_SHVER_GET_TYPE(desc.Version) != static_cast<UINT>(kind) ||
        D3D12_SHVER_GET_MAJOR(desc.Version) != 6u || D3D12_SHVER_GET_MINOR(desc.Version) != 0u ||
        desc.InputParameters != 1u || desc.OutputParameters != 1u || desc.PatchConstantParameters != 0u ||
        desc.BoundResources != (pixel ? 1u : 0u) || desc.ConstantBuffers != 0u)
        return E_INVALIDARG;

    D3D12_SIGNATURE_PARAMETER_DESC in{}, out{};
    hr = reflection->GetInputParameterDesc(0u, &in);
    if (hr != S_OK) return FailureOrFail(hr);
    hr = reflection->GetOutputParameterDesc(0u, &out);
    if (hr != S_OK) return FailureOrFail(hr);
    if (pixel) {
        D3D12_SHADER_INPUT_BIND_DESC srv{};
        hr = reflection->GetResourceBindingDesc(0u, &srv);
        if (hr != S_OK) return FailureOrFail(hr);
        if (srv.Type != D3D_SIT_TEXTURE || srv.Dimension != D3D_SRV_DIMENSION_TEXTURE2DARRAY ||
            srv.ReturnType != D3D_RETURN_TYPE_FLOAT || srv.BindPoint != 0u ||
            srv.BindCount != 1u || srv.Space != 0u ||
            !IsSignature(in, "SV_Position", D3D_NAME_POSITION, D3D_REGISTER_COMPONENT_FLOAT32, 0xfu) ||
            !IsSignature(out, "SV_Depth", D3D_NAME_DEPTH, D3D_REGISTER_COMPONENT_FLOAT32, 0x1u) ||
            Reads(in) != 0x3u || Writes(out) != 0x1u)
            return E_INVALIDARG;
        position = in;
    } else {
        if (!IsSignature(in, "SV_VertexID", D3D_NAME_VERTEX_ID, D3D_REGISTER_COMPONENT_UINT32, 0x1u) ||
            !IsSignature(out, "SV_Position", D3D_NAME_POSITION, D3D_REGISTER_COMPONENT_FLOAT32, 0xfu) ||
            Reads(in) != 0x1u || Writes(out) != 0xfu)
            return E_INVALIDARG;
        position = out;
    }
    position.SemanticName = nullptr; // The reflection object owns the string.
    return S_OK;
}

HRESULT CompileDepthStage(IDxcValidator& validator, IDxcUtils& utils, IDxcCompiler3& compiler, std::string_view hlsl,
    bool pixel, std::vector<std::uint8_t>& bytes, D3D12_SIGNATURE_PARAMETER_DESC& position)
{
    const DxcBuffer source{hlsl.data(), hlsl.size(), DXC_CP_UTF8};
    LPCWSTR flags[]{L"-E", pixel ? L"ps_main" : L"vs_main", L"-T", pixel ? L"ps_6_0" : L"vs_6_0",
        L"-HV", L"2021", L"-Ges", L"-O3"};
    ComPtr<IDxcResult> result;
    HRESULT hr = compiler.Compile(&source, flags, static_cast<UINT32>(std::size(flags)), nullptr,
        IID_PPV_ARGS(result.GetAddressOf()));
    if (hr != S_OK || !result) return FailureOrFail(hr);
    hr = Status(*result.Get());
    if (hr != S_OK) return FailureOrFail(hr);
    ComPtr<IDxcBlob> compiled, checked;
    hr = result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(compiled.GetAddressOf()), nullptr);
    const auto original = Bytes(compiled.Get());
    if (hr != S_OK || !SignedContainer(original)) return FailureOrFail(hr);
    // Save a distinct copy before validation, even if the SDK aliases its inputs.
    std::vector<std::uint8_t> candidate(original.begin(), original.end());
    hr = ValidateUnchangedContainer(validator, *compiled.Get(), candidate, checked);
    if (hr != S_OK) return hr;
    hr = InspectDepthStage(utils, Bytes(checked.Get()), pixel, position);
    if (hr != S_OK) return hr;
    bytes.swap(candidate);
    return S_OK;
}
#endif

} // namespace

#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR)
HRESULT CompileDepthBlitStages(std::string_view vertexHlsl, std::string_view pixelHlsl,
    SignedDepthBlitStages& out) noexcept
try {
    out = {};
    constexpr std::size_t kMaxSourceBytes = 16u * 1024u;
    if (vertexHlsl.empty() || vertexHlsl.size() > kMaxSourceBytes ||
        pixelHlsl.empty() || pixelHlsl.size() > kMaxSourceBytes) return E_INVALIDARG;

    ShaderValidationSdk sdk;
    HRESULT hr = sdk.Open();
    if (hr != S_OK) return hr;
    ComPtr<IDxcCompiler3> compiler;
    hr = sdk.makeTools(CLSID_DxcCompiler, IID_PPV_ARGS(compiler.GetAddressOf()));
    if (hr != S_OK || !compiler) return FailureOrFail(hr);

    // Only the depth pair needs reflection. Release its utility before the
    // SDK modules and share it across the two stage checks.
    ComPtr<IDxcUtils> utils;
    hr = sdk.makeTools(CLSID_DxcUtils, IID_PPV_ARGS(utils.GetAddressOf()));
    if (hr != S_OK || !utils) return FailureOrFail(hr);
    SignedDepthBlitStages candidate;
    D3D12_SIGNATURE_PARAMETER_DESC from{}, to{};
    hr = CompileDepthStage(*sdk.validator.Get(), *utils.Get(), *compiler.Get(), vertexHlsl, false, candidate.vertex, from);
    if (hr != S_OK) return hr;
    hr = CompileDepthStage(*sdk.validator.Get(), *utils.Get(), *compiler.Get(), pixelHlsl, true, candidate.pixel, to);
    if (hr != S_OK) return hr;
    // Both shapes above are exact SV_Position0 f32x4 on stream 0.
    if (from.Register != to.Register || (Reads(to) & ~Writes(from)) != 0u)
        return E_INVALIDARG;

    out.vertex.swap(candidate.vertex);
    out.pixel.swap(candidate.pixel);
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (...) {
    return E_FAIL;
}
#endif

HRESULT CompileNativeSource(std::string_view hlsl, const wchar_t* profile, std::vector<uint8_t>& out,
                            NativeCompileFailureClass* failureClass) noexcept
try {
    // Keep a prior allocation alive until after compiling even if hlsl aliases it.
    [[maybe_unused]] const auto previous = std::move(out);
    out.clear();
    // Register programs expand into multiple statements per instruction.
    if (hlsl.empty() || hlsl.size() > kMaxNativeSourceBytes) return E_INVALIDARG;

    ShaderValidationSdk sdk;
    HRESULT hr = sdk.Open();
    if (hr != S_OK) {
        if (failureClass) *failureClass = NativeCompileFailureClass::SdkOpen;
        return hr;
    }
    ComPtr<IDxcCompiler3> compiler;
    hr = sdk.makeTools(CLSID_DxcCompiler, IID_PPV_ARGS(compiler.GetAddressOf()));
    if (hr != S_OK || !compiler) {
        if (failureClass) *failureClass = NativeCompileFailureClass::SdkOpen;
        return FailureOrFail(hr);
    }

    const DxcBuffer source{hlsl.data(), hlsl.size(), DXC_CP_UTF8};
    // Optimized DXIL above roughly half a megabyte can abort the
    // NVIDIA driver's LLVM 7.0.1 bitcode reader at PSO creation
    // (0xC0000409, reproduced offline on record d93be5da...). The
    // unoptimized lowering keeps functions separate and the driver
    // accepts it; retry oversized results without optimization.
    for (int attempt = 0; attempt < 2; ++attempt) {
    LPCWSTR flags[]{L"-E", L"main", L"-T", profile, L"-HV", L"2021", L"-Ges",
                    attempt == 0 ? L"-O2" : L"-Od"};
    ComPtr<IDxcResult> result;
    hr = compiler->Compile(&source, flags, static_cast<UINT32>(std::size(flags)), nullptr,
        IID_PPV_ARGS(result.GetAddressOf()));
    if (hr != S_OK || !result) {
        if (failureClass) *failureClass = NativeCompileFailureClass::DxcCompile;
        return FailureOrFail(hr);
    }
    hr = Status(*result.Get());
    if (hr != S_OK) {
        if (failureClass) *failureClass = NativeCompileFailureClass::DxcCompile;
        // Surface the bounded compiler diagnostic for failure triage; the
        // failure cache stores only the HRESULT, so this is the only place
        // the reason (syntax vs internal) remains visible.
        ComPtr<IDxcBlob> errors;
        if (SUCCEEDED(result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(errors.GetAddressOf()), nullptr)) &&
            errors && errors->GetBufferPointer()) {
            char message[4200]{};
            const char* prefix = "pc_compat DXC compile failed: ";
            const size_t prefixLen = std::strlen(prefix);
            std::memcpy(message, prefix, prefixLen);
            const size_t available = static_cast<size_t>(errors->GetBufferSize());
            const size_t take = (std::min)(available, sizeof(message) - prefixLen - 1);
            std::memcpy(message + prefixLen, errors->GetBufferPointer(), take);
            message[prefixLen + take] = '\0';
            OutputDebugStringA(message);
        }
        return FailureOrFail(hr);
    }

    ComPtr<IDxcBlob> compiled, checked;
    hr = result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(compiled.GetAddressOf()), nullptr);
    const auto original = Bytes(compiled.Get());
    if (hr != S_OK || !SignedContainer(original)) {
        if (failureClass) *failureClass = NativeCompileFailureClass::DxcOutput;
        return FailureOrFail(hr);
    }

    // Compare independently owned bytes against the official validator output.
    std::vector<std::uint8_t> candidate(original.begin(), original.end());
    hr = ValidateUnchangedContainer(*sdk.validator.Get(), *compiled.Get(), candidate, checked);
    if (hr != S_OK) {
        if (failureClass) *failureClass = NativeCompileFailureClass::Validator;
        return hr;
    }
    if (attempt == 0 && candidate.size() > (512ull << 10)) continue;
    out.swap(candidate);
    return S_OK;
    }
    return E_FAIL;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (...) {
    return E_FAIL;
}

} // namespace pc_compat::translated_shader_cache::owned_cpp_compute
