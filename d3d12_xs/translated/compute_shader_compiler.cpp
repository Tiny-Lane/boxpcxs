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
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace pc_compat::translated_shader_cache::owned_cpp_compute {
namespace {

using Microsoft::WRL::ComPtr;
constexpr std::size_t kMaxDxilBytes = 1024u * 1024u;
constexpr std::size_t kMaxRootBytes = 4096u;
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

struct Module final {
    HMODULE handle = nullptr;
    ~Module() { if (handle) FreeLibrary(handle); }
    Module() = default;
    Module(const Module&) = delete;
    Module& operator=(const Module&) = delete;
};

// Pin the exact named SDK file with no write/delete sharing through all COM
// uses. This private trial never searches PATH or accepts a caller DLL path.
struct PinnedSdkModule final {
    HANDLE file = INVALID_HANDLE_VALUE;
    Module module;

    ~PinnedSdkModule()
    {
        if (module.handle) {
            FreeLibrary(module.handle);
            module.handle = nullptr;
        }
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }

    HRESULT Open(const wchar_t* path, std::string_view expectedHash) noexcept
    {
        file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE) return LastErrorOrFail();

        BY_HANDLE_FILE_INFORMATION info{};
        LARGE_INTEGER length{};
        if (!GetFileInformationByHandle(file, &info) || !GetFileSizeEx(file, &length))
            return LastErrorOrFail();
        if ((info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
            GetFileType(file) != FILE_TYPE_DISK || length.QuadPart <= 0 ||
            length.QuadPart > kMaxSdkFileBytes)
            return HRESULT_FROM_WIN32(ERROR_BAD_EXE_FORMAT);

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

        module.handle = LoadLibraryExW(path, nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module.handle) return LastErrorOrFail();

        wchar_t loaded[MAX_PATH]{};
        const auto count = GetModuleFileNameW(module.handle, loaded, MAX_PATH);
        if (!count || count >= MAX_PATH ||
            CompareStringOrdinal(loaded, -1, path, -1, TRUE) != CSTR_EQUAL)
            return HRESULT_FROM_WIN32(ERROR_BAD_EXE_FORMAT);
        return S_OK;
    }

    DxcCreateInstanceProc Factory() const noexcept
    {
        return std::bit_cast<DxcCreateInstanceProc>(
            GetProcAddress(module.handle, "DxcCreateInstance"));
    }
};

struct RecipeValidationSdk final {
    PinnedSdkModule validatorModule, toolsModule;
    DxcCreateInstanceProc makeTools = nullptr;
    ComPtr<IDxcValidator> validator;
    ComPtr<IDxcUtils> utils;

    HRESULT Open() noexcept
    {
        HRESULT hr = validatorModule.Open(kValidatorPath, kValidatorHash);
        if (hr != S_OK) return hr;
        hr = toolsModule.Open(kCompilerPath, kCompilerHash);
        if (hr != S_OK) return hr;
        const auto makeValidator = validatorModule.Factory();
        makeTools = toolsModule.Factory();
        if (!makeValidator || !makeTools) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);

        hr = makeValidator(CLSID_DxcValidator, IID_PPV_ARGS(validator.GetAddressOf()));
        if (hr != S_OK || !validator) return FailureOrFail(hr);
        hr = makeTools(CLSID_DxcUtils, IID_PPV_ARGS(utils.GetAddressOf()));
        return hr == S_OK && utils ? S_OK : FailureOrFail(hr);
    }
};

enum class Op : std::uint8_t { ThreadX, ThreadY, Constant, ShiftLeft, Add, Xor, LoadU32, StoreU32 };
struct Instruction {
    Op op;
    std::uint8_t a = 0;
    std::uint8_t b = 0;
    std::uint32_t literal = 0;
};

// One owned normalized program: no file, guest metadata, title binding or
// caller data can affect opcode selection. IDs are the one-based indices.
constexpr std::array kProgram{
    Instruction{Op::ThreadX},
    Instruction{Op::ThreadY},
    Instruction{Op::ShiftLeft, 2, 0, 3},
    Instruction{Op::Add, 1, 3},
    Instruction{Op::LoadU32, 4},
    Instruction{Op::Constant, 0, 0, 0x13579bdfu},
    Instruction{Op::Add, 5, 6},
    Instruction{Op::ShiftLeft, 2, 0, 16},
    Instruction{Op::Xor, 7, 8},
    Instruction{Op::Constant, 0, 0, 1},
    Instruction{Op::Xor, 9, 10},
    Instruction{Op::StoreU32, 4, 11}
};
static_assert(kProgram.size() <= 16u && kProgram.back().op == Op::StoreU32);

std::string LowerFixedHlsl()
{
    std::string hlsl = "Buffer<uint> input_data : register(t0);\n"
        "RWBuffer<uint> output_data : register(u0);\n"
        "[numthreads(4, 2, 1)]\nvoid main(uint3 tid : SV_DispatchThreadID) {\n";
    hlsl.reserve(640);
    const auto value = [](unsigned id) { return "v" + std::to_string(id); };
    for (std::size_t i = 0; i < kProgram.size(); ++i) {
        const auto [op, a, b, literal] = kProgram[i];
        if (op == Op::StoreU32) {
            hlsl += "    output_data[" + value(a) + "] = " + value(b) + ";\n}\n";
            return hlsl;
        }
        hlsl += "    uint " + value(static_cast<unsigned>(i + 1u)) + " = ";
        switch (op) {
        case Op::ThreadX: hlsl += "tid.x"; break;
        case Op::ThreadY: hlsl += "tid.y"; break;
        case Op::Constant: hlsl += std::to_string(literal) + "u"; break;
        case Op::ShiftLeft: hlsl += value(a) + " << " + std::to_string(literal) + "u"; break;
        case Op::Add: hlsl += value(a) + " + " + value(b); break;
        case Op::Xor: hlsl += value(a) + " ^ " + value(b); break;
        case Op::LoadU32: hlsl += "input_data.Load(" + value(a) + ")"; break;
        default: return {};
        }
        hlsl += ";\n";
    }
    return {};
}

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

HRESULT CheckBindings(IDxcUtils& utils, std::span<const std::uint8_t> code) noexcept
{
    const DxcBuffer source{code.data(), code.size(), 0u};
    ComPtr<ID3D12ShaderReflection> reflection;
    HRESULT hr = utils.CreateReflection(&source, IID_PPV_ARGS(reflection.GetAddressOf()));
    if (hr != S_OK || !reflection) return FailureOrFail(hr);
    D3D12_SHADER_DESC desc{};
    hr = reflection->GetDesc(&desc);
    if (hr != S_OK) return FailureOrFail(hr);
    UINT x = 0, y = 0, z = 0;
    if (D3D12_SHVER_GET_TYPE(desc.Version) != D3D12_SHVER_COMPUTE_SHADER ||
        D3D12_SHVER_GET_MAJOR(desc.Version) != 6u || D3D12_SHVER_GET_MINOR(desc.Version) != 0u ||
        reflection->GetThreadGroupSize(&x, &y, &z) != 8u || x != 4u || y != 2u || z != 1u ||
        desc.BoundResources != 2u || desc.ConstantBuffers != 0u) return E_INVALIDARG;
    bool srv = false, uav = false;
    for (UINT i = 0; i < desc.BoundResources; ++i) {
        D3D12_SHADER_INPUT_BIND_DESC b{};
        hr = reflection->GetResourceBindingDesc(i, &b);
        if (hr != S_OK) return FailureOrFail(hr);
        if (b.BindPoint != 0u || b.BindCount != 1u || b.Space != 0u ||
            b.Dimension != D3D_SRV_DIMENSION_BUFFER || b.ReturnType != D3D_RETURN_TYPE_UINT)
            return E_INVALIDARG;
        if (b.Type == D3D_SIT_TEXTURE && !srv) srv = true;
        else if (b.Type == D3D_SIT_UAV_RWTYPED && !uav) uav = true;
        else return E_INVALIDARG;
    }
    return srv && uav ? S_OK : E_INVALIDARG;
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

HRESULT ValidateExactSignedShader(RecipeValidationSdk& sdk, IDxcBlob& input,
    std::span<const std::uint8_t> original, std::uint32_t& attempts) noexcept
{
    ComPtr<IDxcBlob> checked;
    ++attempts;
    const HRESULT hr = ValidateUnchangedContainer(*sdk.validator.Get(), input, original, checked);
    return hr == S_OK ? CheckBindings(*sdk.utils.Get(), Bytes(checked.Get())) : hr;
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

HRESULT CompileDepthStage(RecipeValidationSdk& sdk, IDxcCompiler3& compiler, std::string_view hlsl,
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

#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_SEED_IR)
HRESULT CheckDepthSeedBindings(IDxcUtils& utils, std::span<const std::uint8_t> code) noexcept
{
    const DxcBuffer source{code.data(), code.size(), 0u};
    ComPtr<ID3D12ShaderReflection> reflection;
    HRESULT hr = utils.CreateReflection(&source, IID_PPV_ARGS(reflection.GetAddressOf()));
    if (hr != S_OK || !reflection) return FailureOrFail(hr);

    D3D12_SHADER_DESC desc{};
    hr = reflection->GetDesc(&desc);
    if (hr != S_OK) return FailureOrFail(hr);
    UINT x = 0u, y = 0u, z = 0u;
    if (D3D12_SHVER_GET_TYPE(desc.Version) != static_cast<UINT>(D3D12_SHVER_COMPUTE_SHADER) ||
        D3D12_SHVER_GET_MAJOR(desc.Version) != 6u || D3D12_SHVER_GET_MINOR(desc.Version) != 0u ||
        reflection->GetThreadGroupSize(&x, &y, &z) != 64u || x != 8u || y != 8u || z != 1u ||
        desc.InputParameters != 0u || desc.OutputParameters != 0u ||
        desc.BoundResources != 3u || desc.ConstantBuffers != 1u)
        return E_INVALIDARG;

    constexpr char constantsName[] = "SeedConstants";
    D3D12_SHADER_INPUT_BIND_DESC srv{}, uav{}, cbv{};
    hr = reflection->GetResourceBindingDescByName("g_footprint", &srv);
    if (hr != S_OK) return FailureOrFail(hr);
    hr = reflection->GetResourceBindingDescByName("g_seedFloat", &uav);
    if (hr != S_OK) return FailureOrFail(hr);
    hr = reflection->GetResourceBindingDescByName(constantsName, &cbv);
    if (hr != S_OK) return FailureOrFail(hr);
    const auto singleSlotZero = [](const D3D12_SHADER_INPUT_BIND_DESC& binding) noexcept {
        return binding.BindPoint == 0u && binding.Space == 0u && binding.BindCount == 1u;
    };
    // The SRV is raw, so there is no typed ReturnType to compare. For the
    // typed UAV, the float scalar declaration is distinct from the view's DXGI format.
    if (!singleSlotZero(srv) || srv.Type != D3D_SIT_BYTEADDRESS ||
        srv.Dimension != D3D_SRV_DIMENSION_BUFFER ||
        !singleSlotZero(uav) || uav.Type != D3D_SIT_UAV_RWTYPED ||
        uav.Dimension != D3D_SRV_DIMENSION_TEXTURE2DARRAY || uav.ReturnType != D3D_RETURN_TYPE_FLOAT ||
        (uav.uFlags & static_cast<UINT>(D3D_SIF_TEXTURE_COMPONENTS)) != 0u ||
        !singleSlotZero(cbv) || cbv.Type != D3D_SIT_CBUFFER)
        return E_INVALIDARG;

    auto* const constants = reflection->GetConstantBufferByName(constantsName);
    if (!constants) return E_INVALIDARG;
    D3D12_SHADER_BUFFER_DESC buffer{};
    hr = constants->GetDesc(&buffer);
    if (hr != S_OK) return FailureOrFail(hr);
    // DXC rounds the reflection size to 16 bytes. Only the three actual
    // DWORDs are visible through the existing root constants.
    if (buffer.Type != D3D_CT_CBUFFER || buffer.Variables != 3u || buffer.Size != 16u)
        return E_INVALIDARG;
    constexpr const char* fields[]{"g_width", "g_height", "g_pitch"};
    for (UINT i = 0u; i < 3u; ++i) {
        auto* const variable = constants->GetVariableByName(fields[i]);
        if (!variable) return E_INVALIDARG;
        D3D12_SHADER_VARIABLE_DESC field{};
        hr = variable->GetDesc(&field);
        if (hr != S_OK) return FailureOrFail(hr);
        if (field.Size != 4u || field.StartOffset != i * 4u ||
            (field.uFlags & static_cast<UINT>(D3D_SVF_USED)) == 0u)
            return E_INVALIDARG;
        auto* const reflectedType = variable->GetType();
        if (!reflectedType) return E_INVALIDARG;
        D3D12_SHADER_TYPE_DESC type{};
        hr = reflectedType->GetDesc(&type);
        if (hr != S_OK) return FailureOrFail(hr);
        if (type.Type != D3D_SVT_UINT || type.Class != D3D_SVC_SCALAR ||
            type.Rows != 1u || type.Columns != 1u || type.Elements != 0u || type.Members != 0u)
            return E_INVALIDARG;
    }
    return S_OK;
}
#endif

#if defined(PC_COMPAT_ENABLE_OWNED_GRAPHICS_MASK_PROOF)
constexpr UINT32 kGraphicsMaskPsv = DXC_FOURCC('P', 'S', 'V', '0');

std::uint32_t GraphicsMaskWord(std::span<const std::uint8_t, 4> bytes) noexcept
{
    return std::uint32_t{bytes[0]} | (std::uint32_t{bytes[1]} << 8u) |
        (std::uint32_t{bytes[2]} << 16u) | (std::uint32_t{bytes[3]} << 24u);
}

bool GraphicsMaskTakeWord(std::span<const std::uint8_t>& bytes, std::uint32_t& out) noexcept
{
    if (bytes.size() < 4u) return false;
    out = GraphicsMaskWord(bytes.first<4>());
    bytes = bytes.subspan(4u);
    return true;
}

bool GraphicsMaskPsvName(std::span<const std::uint8_t> table, std::uint32_t offset,
    std::string_view expected) noexcept
{
    return offset < table.size() && expected.size() < table.size() - offset &&
        table[offset + expected.size()] == 0u &&
        std::memcmp(table.data() + offset, expected.data(), expected.size()) == 0;
}

// ID3D12ShaderReflection does not expose interpolation. Use the official
// container reader on the already independently validated blob, then read
// only the fixed fixture's PSVRuntimeInfo3 and lone PS input element. Windows
// SDK 28000 emits 52-byte runtime info and 16-byte elements for this pair.
// Layout: Microsoft DXC, DxilPipelineStateValidation.h.
HRESULT CheckGraphicsMaskPsv(RecipeValidationSdk& sdk, IDxcBlob& checked, bool pixel) noexcept
{
    ComPtr<IDxcContainerReflection> container;
    HRESULT hr = sdk.makeTools(CLSID_DxcContainerReflection, IID_PPV_ARGS(container.GetAddressOf()));
    if (hr != S_OK || !container) return FailureOrFail(hr);
    hr = container->Load(&checked);
    if (hr != S_OK) return FailureOrFail(hr);

    UINT32 count = 0u;
    hr = container->GetPartCount(&count);
    if (hr != S_OK) return FailureOrFail(hr);
    UINT32 psvIndex = count;
    for (UINT32 i = 0u; i < count; ++i) {
        UINT32 kind = 0u;
        hr = container->GetPartKind(i, &kind);
        if (hr != S_OK) return FailureOrFail(hr);
        if (kind == DXC_PART_ROOT_SIGNATURE) return E_INVALIDARG;
        if (kind == kGraphicsMaskPsv) {
            if (psvIndex != count) return E_INVALIDARG;
            psvIndex = i;
        }
    }
    if (psvIndex == count) return E_INVALIDARG;
    ComPtr<IDxcBlob> part;
    hr = container->GetPartContent(psvIndex, part.GetAddressOf());
    if (hr != S_OK || !part) return FailureOrFail(hr);

    auto bytes = Bytes(part.Get());
    std::uint32_t size = 0u, resourceCount = 0u, stringBytes = 0u;
    if (!GraphicsMaskTakeWord(bytes, size) || size != 52u || size > bytes.size())
        return E_INVALIDARG;
    const auto runtime = bytes.first<52>();
    bytes = bytes.subspan(size);
    if (runtime[24] != (pixel ? 0u : 1u) || runtime[25] != 0u ||
        runtime[28] != (pixel ? 1u : 2u) || runtime[29] != (pixel ? 1u : 2u) || runtime[30] != 0u ||
        !GraphicsMaskTakeWord(bytes, resourceCount) || resourceCount != 0u ||
        !GraphicsMaskTakeWord(bytes, stringBytes) || stringBytes % 4u != 0u || stringBytes > bytes.size())
        return E_INVALIDARG;
    const auto strings = bytes.first(stringBytes);
    bytes = bytes.subspan(stringBytes);
    if (!GraphicsMaskPsvName(strings, GraphicsMaskWord(runtime.subspan<48, 4>()),
            pixel ? "ps_main" : "vs_main"))
        return E_INVALIDARG;
    if (!pixel) return S_OK;

    std::uint32_t indices = 0u, stride = 0u;
    if (!GraphicsMaskTakeWord(bytes, indices) || !indices || indices > bytes.size() / 4u)
        return E_INVALIDARG;
    const auto indexTable = bytes.first(std::size_t{indices} * 4u);
    bytes = bytes.subspan(indexTable.size());
    if (!GraphicsMaskTakeWord(bytes, stride) || stride != 16u || bytes.size() < 2u * stride)
        return E_INVALIDARG;
    const auto row = bytes.first<16>();
    const auto semanticIndex = GraphicsMaskWord(row.subspan<4, 4>());
    constexpr std::uint8_t kLinearPerspectiveCenter = 2u; // DXIL::InterpolationMode::Linear.
    return semanticIndex < indices &&
        GraphicsMaskWord(indexTable.subspan(std::size_t{semanticIndex} * 4u).first<4>()) == 0u &&
        GraphicsMaskPsvName(strings, GraphicsMaskWord(row.first<4>()), "TEXCOORD") &&
        row[8] == 1u && row[9] == 0u && row[10] == 0x42u && row[11] == 0u &&
        row[13] == kLinearPerspectiveCenter ? S_OK : E_INVALIDARG;
}

struct GraphicsMaskSignature {
    const char* name;
    D3D_NAME systemValue;
    UINT reg;
    BYTE mask;
};

HRESULT CheckGraphicsMaskSignature(IDxcUtils& utils, IDxcBlob& checked, bool pixel) noexcept
{
    const auto bytes = Bytes(&checked);
    const DxcBuffer source{bytes.data(), bytes.size(), 0u};
    ComPtr<ID3D12ShaderReflection> reflection;
    HRESULT hr = utils.CreateReflection(&source, IID_PPV_ARGS(reflection.GetAddressOf()));
    if (hr != S_OK || !reflection) return FailureOrFail(hr);
    D3D12_SHADER_DESC desc{};
    hr = reflection->GetDesc(&desc);
    if (hr != S_OK) return FailureOrFail(hr);
    const auto kind = pixel ? D3D12_SHVER_PIXEL_SHADER : D3D12_SHVER_VERTEX_SHADER;
    const UINT expectedParams = pixel ? 1u : 2u;
    if (D3D12_SHVER_GET_TYPE(desc.Version) != static_cast<UINT>(kind) ||
        D3D12_SHVER_GET_MAJOR(desc.Version) != 6u || D3D12_SHVER_GET_MINOR(desc.Version) != 0u ||
        desc.InputParameters != expectedParams || desc.OutputParameters != expectedParams ||
        desc.BoundResources != 0u || desc.ConstantBuffers != 0u || desc.PatchConstantParameters != 0u)
        return E_INVALIDARG;

    constexpr GraphicsMaskSignature vertexInputs[]{
        {"POSITION", D3D_NAME_UNDEFINED, 0u, 0xfu}, {"TEXCOORD", D3D_NAME_UNDEFINED, 1u, 0x3u}};
    constexpr GraphicsMaskSignature vertexOutputs[]{
        {"TEXCOORD", D3D_NAME_UNDEFINED, 0u, 0x3u}, {"SV_Position", D3D_NAME_POSITION, 1u, 0xfu}};
    constexpr GraphicsMaskSignature pixelInput{"TEXCOORD", D3D_NAME_UNDEFINED, 0u, 0x3u};
    constexpr GraphicsMaskSignature pixelOutput{"SV_Target", D3D_NAME_TARGET, 0u, 0xfu};
    for (UINT side = 0u; side < 2u; ++side) {
        const bool output = side != 0u;
        for (UINT i = 0; i < expectedParams; ++i) {
            const auto& expected = pixel ? (output ? pixelOutput : pixelInput) :
                (output ? vertexOutputs[i] : vertexInputs[i]);
            D3D12_SIGNATURE_PARAMETER_DESC slot{};
            hr = output ? reflection->GetOutputParameterDesc(i, &slot) :
                reflection->GetInputParameterDesc(i, &slot);
            if (hr != S_OK) return FailureOrFail(hr);
            const UINT used = static_cast<UINT>(slot.Mask) &
                (output ? ~static_cast<UINT>(slot.ReadWriteMask) : static_cast<UINT>(slot.ReadWriteMask));
            if (!slot.SemanticName || _stricmp(slot.SemanticName, expected.name) != 0 ||
                slot.SemanticIndex != 0u || slot.Stream != 0u || slot.Register != expected.reg ||
                slot.ComponentType != D3D_REGISTER_COMPONENT_FLOAT32 || slot.SystemValueType != expected.systemValue ||
                slot.MinPrecision != D3D_MIN_PRECISION_DEFAULT || slot.Mask != expected.mask || used != expected.mask)
                return E_INVALIDARG;
        }
    }
    return S_OK;
}

HRESULT CheckGraphicsMaskStage(RecipeValidationSdk& sdk, IDxcBlob& input,
    std::span<const std::uint8_t> original, bool pixel, std::uint32_t& validateCalls) noexcept
{
    ComPtr<IDxcBlob> checked;
    ++validateCalls;
    HRESULT hr = ValidateUnchangedContainer(*sdk.validator.Get(), input, original, checked);
    if (hr != S_OK) return hr;
    hr = CheckGraphicsMaskSignature(*sdk.utils.Get(), *checked.Get(), pixel);
    return hr == S_OK ? CheckGraphicsMaskPsv(sdk, *checked.Get(), pixel) : hr;
}

HRESULT CompileGraphicsMaskStage(RecipeValidationSdk& sdk, IDxcCompiler3& compiler,
    std::string_view hlsl, bool pixel, std::vector<std::uint8_t>& signedBytes,
    std::uint32_t& compileCalls, std::uint32_t& validateCalls)
{
    const DxcBuffer source{hlsl.data(), hlsl.size(), DXC_CP_UTF8};
    LPCWSTR flags[]{L"-pack-prefix-stable", L"-E", pixel ? L"ps_main" : L"vs_main",
        L"-T", pixel ? L"ps_6_0" : L"vs_6_0"};
    ComPtr<IDxcResult> result;
    ++compileCalls;
    HRESULT hr = compiler.Compile(&source, flags, static_cast<UINT32>(std::size(flags)), nullptr,
        IID_PPV_ARGS(result.GetAddressOf()));
    if (hr != S_OK || !result) return FailureOrFail(hr);
    hr = Status(*result.Get());
    if (hr != S_OK) return FailureOrFail(hr);

    ComPtr<IDxcBlob> compiled;
    hr = result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(compiled.GetAddressOf()), nullptr);
    const auto original = Bytes(compiled.Get());
    if (hr != S_OK || !SignedContainer(original)) return FailureOrFail(hr);
    std::vector<std::uint8_t> candidate(original.begin(), original.end());
    hr = CheckGraphicsMaskStage(sdk, *compiled.Get(), candidate, pixel, validateCalls);
    if (hr == S_OK) signedBytes.swap(candidate);
    return hr;
}
#endif

HRESULT SerializeRoot(std::vector<std::uint8_t>& out)
{
    // Match the desktop runtime's System32 selection without loading or
    // initializing its unrelated device/factory entry points.
    constexpr wchar_t suffix[] = L"\\d3d12.dll";
    wchar_t systemPath[MAX_PATH]{};
    const auto length = GetSystemDirectoryW(systemPath, MAX_PATH);
    if (!length) return LastErrorOrFail();
    if (static_cast<std::size_t>(length) + std::size(suffix) > std::size(systemPath))
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    std::copy(std::begin(suffix), std::end(suffix), systemPath + length);

    Module d3d;
    d3d.handle = LoadLibraryExW(systemPath, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!d3d.handle) return LastErrorOrFail();
    wchar_t loaded[MAX_PATH]{};
    const auto count = GetModuleFileNameW(d3d.handle, loaded, MAX_PATH);
    if (!count) return LastErrorOrFail();
    if (count >= MAX_PATH ||
        CompareStringOrdinal(loaded, -1, systemPath, -1, TRUE) != CSTR_EQUAL)
        return HRESULT_FROM_WIN32(ERROR_BAD_EXE_FORMAT);

    const auto serialize = std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(d3d.handle, "D3D12SerializeRootSignature"));
    if (!serialize) return LastErrorOrFail();

    constexpr D3D12_DESCRIPTOR_RANGE ranges[]{
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1u, 0u, 0u, 0u},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 0u, 0u, 0u}
    };
    D3D12_ROOT_PARAMETER params[2]{};
    for (std::size_t i = 0; i < std::size(params); ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[i].DescriptorTable = {1u, &ranges[i]};
        params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    const D3D12_ROOT_SIGNATURE_DESC desc{2u, params, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> root;
    const HRESULT hr = serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, root.GetAddressOf(), nullptr);
    if (hr != S_OK || !root || !root->GetBufferPointer() ||
        !root->GetBufferSize() || root->GetBufferSize() > kMaxRootBytes) return FailureOrFail(hr);
    const auto* bytes = static_cast<const std::uint8_t*>(root->GetBufferPointer());
    out.assign(bytes, bytes + root->GetBufferSize());
    return S_OK;
}

} // namespace

HRESULT CompileFixedRecipe(CompiledTrialRecipe& out) noexcept
try {
    out = {};
    RecipeValidationSdk sdk;
    HRESULT hr = sdk.Open();
    if (hr != S_OK) return hr;
    ComPtr<IDxcCompiler3> compiler;
    hr = sdk.makeTools(CLSID_DxcCompiler, IID_PPV_ARGS(compiler.GetAddressOf()));
    if (hr != S_OK || !compiler) return FailureOrFail(hr);

    ++out.lowerCalls;
    const auto hlsl = LowerFixedHlsl();
    if (hlsl.empty()) return E_FAIL;
    const DxcBuffer source{hlsl.data(), hlsl.size(), DXC_CP_UTF8};
    LPCWSTR flags[]{L"-E", L"main", L"-T", L"cs_6_0", L"-HV", L"2021", L"-Ges", L"-O3"};
    ComPtr<IDxcResult> result;
    ++out.compileCalls;
    hr = compiler->Compile(&source, flags, static_cast<UINT32>(std::size(flags)), nullptr,
        IID_PPV_ARGS(result.GetAddressOf()));
    if (hr != S_OK || !result) return FailureOrFail(hr);
    hr = Status(*result.Get());
    if (hr != S_OK) return FailureOrFail(hr);
    ComPtr<IDxcBlob> compiled;
    hr = result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(compiled.GetAddressOf()), nullptr);
    const auto original = Bytes(compiled.Get());
    if (hr != S_OK || !SignedContainer(original)) return FailureOrFail(hr);
    // Own the original bytes before invocation; even an in-place validator
    // could not make the unchanged-byte check compare an alias with itself.
    std::vector<std::uint8_t> shader(original.begin(), original.end());

    hr = ValidateExactSignedShader(sdk, *compiled.Get(), shader, out.validateCalls);
    if (hr != S_OK) return hr;

    std::vector<std::uint8_t> root;
    hr = SerializeRoot(root);
    if (hr != S_OK) return hr;
    out.signedDxil.swap(shader);
    out.serializedRoot.swap(root);
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (...) {
    return E_FAIL;
}

HRESULT RestoreFixedRecipe(std::span<const std::uint8_t> shader,
    std::span<const std::uint8_t> root, CompiledTrialRecipe& out) noexcept
try {
    // Keep a previous result alive even if caller spans refer to that result.
    [[maybe_unused]] const auto previous = std::move(out);
    out = {};
    if (shader.size() > kMaxDxilBytes || !SignedContainer(shader) ||
        root.empty() || root.size() > kMaxRootBytes) return E_INVALIDARG;

    std::vector<std::uint8_t> canonicalRoot;
    HRESULT hr = SerializeRoot(canonicalRoot);
    if (hr != S_OK) return hr;
    if (!std::equal(root.begin(), root.end(), canonicalRoot.begin(), canonicalRoot.end()))
        return E_INVALIDARG;

    RecipeValidationSdk sdk;
    hr = sdk.Open();
    if (hr != S_OK) return hr;
    // Unlike pinning a blob in-place, CreateBlob copies the archive input.
    // Keep the source span independent for comparison with validator output.
    ComPtr<IDxcBlobEncoding> input;
    hr = sdk.utils->CreateBlob(shader.data(), static_cast<UINT32>(shader.size()), DXC_CP_ACP,
        input.GetAddressOf());
    if (hr != S_OK || !input) return FailureOrFail(hr);
    hr = ValidateExactSignedShader(sdk, *input.Get(), shader, out.validateCalls);
    if (hr != S_OK) return hr;

    std::vector<std::uint8_t> exactShader(shader.begin(), shader.end());
    out.signedDxil.swap(exactShader);
    out.serializedRoot.swap(canonicalRoot);
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (...) {
    return E_FAIL;
}

#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR)
HRESULT CompileDepthBlitStages(std::string_view vertexHlsl, std::string_view pixelHlsl,
    SignedDepthBlitStages& out) noexcept
try {
    out = {};
    constexpr std::size_t kMaxSourceBytes = 16u * 1024u;
    if (vertexHlsl.empty() || vertexHlsl.size() > kMaxSourceBytes ||
        pixelHlsl.empty() || pixelHlsl.size() > kMaxSourceBytes) return E_INVALIDARG;

    RecipeValidationSdk sdk;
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

static HRESULT CompileChecked(std::string_view hlsl, const wchar_t* entry, const wchar_t* profile,
    std::vector<std::uint8_t>& out, size_t maxSourceBytes = 16u * 1024u) noexcept
try {
    // Keep a prior allocation alive until after compiling even if hlsl aliases it.
    [[maybe_unused]] const auto previous = std::move(out);
    out.clear();
    if (hlsl.empty() || hlsl.size() > maxSourceBytes) return E_INVALIDARG;

    RecipeValidationSdk sdk;
    HRESULT hr = sdk.Open();
    if (hr != S_OK) return hr;
    ComPtr<IDxcCompiler3> compiler;
    hr = sdk.makeTools(CLSID_DxcCompiler, IID_PPV_ARGS(compiler.GetAddressOf()));
    if (hr != S_OK || !compiler) return FailureOrFail(hr);

    const DxcBuffer source{hlsl.data(), hlsl.size(), DXC_CP_UTF8};
    LPCWSTR flags[]{L"-E", entry, L"-T", profile, L"-HV", L"2021", L"-Ges", L"-O3"};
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
#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_SEED_IR)
    if (std::wstring_view(entry) == L"SeedFloat32") {
        hr = CheckDepthSeedBindings(*sdk.utils.Get(), Bytes(checked.Get()));
        if (hr != S_OK) return hr;
    }
#endif
    out.swap(candidate);
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (...) {
    return E_FAIL;
}

HRESULT CompileNativeSource(std::string_view source, const wchar_t* profile, std::vector<uint8_t>& dxil) noexcept
{
    // Register programs expand into one or more statements per instruction.
    // Keep the DXIL size bound and the independent validator for every stage.
    return CompileChecked(source, L"main", profile, dxil, 512u * 1024u);
}

#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_SEED_IR)
HRESULT CompileDepthSeedFloat32(std::string_view hlsl, std::vector<std::uint8_t>& out) noexcept
{
    return CompileChecked(hlsl, L"SeedFloat32", L"cs_6_0", out);
}
#endif

#if defined(PC_COMPAT_ENABLE_OWNED_GRAPHICS_MASK_PROOF)
HRESULT CompileGraphicsMaskStages(std::string_view vs, std::string_view ps,
    SignedGraphicsMaskStages& out) noexcept
try {
    [[maybe_unused]] const auto previous = std::move(out);
    out = {};
    constexpr std::size_t kMaxSourceBytes = 16u * 1024u;
    if (vs.empty() || vs.size() > kMaxSourceBytes || ps.empty() || ps.size() > kMaxSourceBytes)
        return E_INVALIDARG;
    RecipeValidationSdk sdk;
    HRESULT hr = sdk.Open();
    if (hr != S_OK) return hr;
    ComPtr<IDxcCompiler3> compiler;
    hr = sdk.makeTools(CLSID_DxcCompiler, IID_PPV_ARGS(compiler.GetAddressOf()));
    if (hr != S_OK || !compiler) return FailureOrFail(hr);

    std::vector<std::uint8_t> vertex, pixel;
    hr = CompileGraphicsMaskStage(sdk, *compiler.Get(), vs, false, vertex,
        out.compileCalls, out.validateCalls);
    if (hr != S_OK) return hr;
    hr = CompileGraphicsMaskStage(sdk, *compiler.Get(), ps, true, pixel,
        out.compileCalls, out.validateCalls);
    if (hr != S_OK) return hr;
    out.vertex.swap(vertex);
    out.pixel.swap(pixel);
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (...) {
    return E_FAIL;
}

HRESULT ValidateGraphicsMaskStages(std::span<const std::uint8_t> vs,
    std::span<const std::uint8_t> ps, std::uint32_t& validateCalls) noexcept
{
    validateCalls = 0u;
    if (vs.size() > kMaxDxilBytes || !SignedContainer(vs) ||
        ps.size() > kMaxDxilBytes || !SignedContainer(ps)) return E_INVALIDARG;
    RecipeValidationSdk sdk;
    HRESULT hr = sdk.Open();
    if (hr != S_OK) return hr;
    const auto verify = [&](std::span<const std::uint8_t> bytes, bool pixel) noexcept {
        ComPtr<IDxcBlobEncoding> input;
        const HRESULT copy = sdk.utils->CreateBlob(bytes.data(), static_cast<UINT32>(bytes.size()),
            DXC_CP_ACP, input.GetAddressOf());
        if (copy != S_OK || !input) return FailureOrFail(copy);
        return CheckGraphicsMaskStage(sdk, *input.Get(), bytes, pixel, validateCalls);
    };
    hr = verify(vs, false);
    return hr == S_OK ? verify(ps, true) : hr;
}
#endif

} // namespace pc_compat::translated_shader_cache::owned_cpp_compute
