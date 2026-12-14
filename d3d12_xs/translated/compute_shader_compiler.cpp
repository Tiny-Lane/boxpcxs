#include "compute_shader_compiler.h"

#include "common/sha256.h"

#include <d3d12.h>
#include <d3d12shader.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <iterator>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace pc_compat::translated_shader_cache::owned_cpp_compute {
namespace {

using Microsoft::WRL::ComPtr;
constexpr std::size_t kMaxDxilBytes = 1024u * 1024u;
constexpr LONGLONG kMaxSdkFileBytes = 32LL * 1024LL * 1024LL;
constexpr wchar_t kCompilerPath[] =
    LR"(C:\Program Files (x86)\Windows Kits\10\bin\10.0.28000.0\x64\dxcompiler.dll)";
constexpr wchar_t kValidatorPath[] =
    LR"(C:\Program Files (x86)\Windows Kits\10\bin\10.0.28000.0\x64\dxil.dll)";
constexpr std::string_view kCompilerHash =
    "906501ce1df5540f7960b70da99a7eb76361d42e714605bb4ad15df8ff25152a";
constexpr std::string_view kValidatorHash =
    "6733bfe8829c830a04456ab77d96124c81d3a582e703d160743c83c4c1e9ad9d";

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
        if (expectedHash != hex) return HRESULT_FROM_WIN32(ERROR_INVALID_IMAGE_HASH);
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
        static VerifiedSdkFile validation{kValidatorPath, kValidatorHash};
        static VerifiedSdkFile tools{kCompilerPath, kCompilerHash};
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
    ComPtr<IDxcUtils> utils;

    HRESULT Open()
    {
        HRESULT hr = modules->Open();
        if (hr != S_OK) return hr;
        makeTools = modules->toolsModule.factory;
        hr = modules->validatorModule.factory(CLSID_DxcValidator, IID_PPV_ARGS(validator.GetAddressOf()));
        if (hr != S_OK || !validator) return FailureOrFail(hr);
        hr = makeTools(CLSID_DxcUtils, IID_PPV_ARGS(utils.GetAddressOf()));
        return hr == S_OK && utils ? S_OK : FailureOrFail(hr);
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

HRESULT CompileDepthStage(ShaderValidationSdk& sdk, IDxcCompiler3& compiler, std::string_view hlsl,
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
    hr = ValidateUnchangedContainer(*sdk.validator.Get(), *compiled.Get(), candidate, checked);
    if (hr != S_OK) return hr;
    hr = InspectDepthStage(*sdk.utils.Get(), Bytes(checked.Get()), pixel, position);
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

    SignedDepthBlitStages candidate;
    D3D12_SIGNATURE_PARAMETER_DESC from{}, to{};
    hr = CompileDepthStage(sdk, *compiler.Get(), vertexHlsl, false, candidate.vertex, from);
    if (hr != S_OK) return hr;
    hr = CompileDepthStage(sdk, *compiler.Get(), pixelHlsl, true, candidate.pixel, to);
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

HRESULT CompileNativeSource(std::string_view hlsl, const wchar_t* profile, std::vector<uint8_t>& out) noexcept
try {
    // Keep a prior allocation alive until after compiling even if hlsl aliases it.
    [[maybe_unused]] const auto previous = std::move(out);
    out.clear();
    // Register programs expand into multiple statements per instruction.
    if (hlsl.empty() || hlsl.size() > kMaxNativeSourceBytes) return E_INVALIDARG;

    ShaderValidationSdk sdk;
    HRESULT hr = sdk.Open();
    if (hr != S_OK) return hr;
    ComPtr<IDxcCompiler3> compiler;
    hr = sdk.makeTools(CLSID_DxcCompiler, IID_PPV_ARGS(compiler.GetAddressOf()));
    if (hr != S_OK || !compiler) return FailureOrFail(hr);

    const DxcBuffer source{hlsl.data(), hlsl.size(), DXC_CP_UTF8};
    LPCWSTR flags[]{L"-E", L"main", L"-T", profile, L"-HV", L"2021", L"-Ges", L"-O3"};
    ComPtr<IDxcResult> result;
    hr = compiler->Compile(&source, flags, static_cast<UINT32>(std::size(flags)), nullptr,
        IID_PPV_ARGS(result.GetAddressOf()));
    if (hr != S_OK || !result) return FailureOrFail(hr);
    hr = Status(*result.Get());
    if (hr != S_OK) return FailureOrFail(hr);

    ComPtr<IDxcBlob> compiled, checked;
    hr = result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(compiled.GetAddressOf()), nullptr);
    const auto original = Bytes(compiled.Get());
    if (hr != S_OK || !SignedContainer(original)) return FailureOrFail(hr);

    // Compare independently owned bytes against the official validator output.
    std::vector<std::uint8_t> candidate(original.begin(), original.end());
    hr = ValidateUnchangedContainer(*sdk.validator.Get(), *compiled.Get(), candidate, checked);
    if (hr != S_OK) return hr;
    out.swap(candidate);
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (...) {
    return E_FAIL;
}

} // namespace pc_compat::translated_shader_cache::owned_cpp_compute
