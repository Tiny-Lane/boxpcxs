#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "hud_overlay.h"

#include <d3dcompiler.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace pc_compat {

namespace {

// Dynamic System32 d3d12.dll / d3dcompiler_47.dll helpers (zero static imports).
HRESULT LoadAndPinSystemDll(const wchar_t* dllSuffix, size_t suffixBytes, HMODULE* outPinned) noexcept
{
    if (!dllSuffix || suffixBytes == 0u || !outPinned) {
        return E_INVALIDARG;
    }
    *outPinned = nullptr;

    wchar_t path[MAX_PATH]{};
    const UINT dirLen = GetSystemDirectoryW(path, ARRAYSIZE(path));
    if (!dirLen) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    const size_t suffixChars = suffixBytes / sizeof(wchar_t);
    if (dirLen > ARRAYSIZE(path) - suffixChars) {
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    std::memcpy(path + dirLen, dllSuffix, suffixBytes);

    const HMODULE loaded = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!loaded) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(loaded),
            &pinned)) {
        const DWORD err = GetLastError();
        FreeLibrary(loaded);
        return HRESULT_FROM_WIN32(err);
    }
    FreeLibrary(loaded);
    *outPinned = pinned;
    return S_OK;
}

struct SystemD3D12SerializeProcs {
    HRESULT status = E_FAIL;
    PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serializeVersioned = nullptr;
    PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serializeV1 = nullptr;
};

SystemD3D12SerializeProcs LoadSystemD3D12SerializeProcs() noexcept
{
    SystemD3D12SerializeProcs procs{};
    constexpr wchar_t kSuffix[] = L"\\d3d12.dll";
    HMODULE pinned = nullptr;
    procs.status = LoadAndPinSystemDll(kSuffix, sizeof(kSuffix), &pinned);
    if (FAILED(procs.status) || !pinned) {
        return procs;
    }

    procs.serializeVersioned = std::bit_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
        GetProcAddress(pinned, "D3D12SerializeVersionedRootSignature"));
    procs.serializeV1 = std::bit_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
        GetProcAddress(pinned, "D3D12SerializeRootSignature"));
    procs.status = (procs.serializeVersioned || procs.serializeV1)
        ? S_OK
        : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    return procs;
}

const SystemD3D12SerializeProcs& GetD3D12SerializeProcs() noexcept
{
    static const SystemD3D12SerializeProcs procs = LoadSystemD3D12SerializeProcs();
    return procs;
}

using PfnD3DCompile = decltype(&D3DCompile);

struct SystemD3DCompilerProcs {
    HRESULT status = E_FAIL;
    PfnD3DCompile compile = nullptr;
};

SystemD3DCompilerProcs LoadSystemD3DCompilerProcs() noexcept
{
    SystemD3DCompilerProcs procs{};
    constexpr wchar_t kSuffix[] = L"\\d3dcompiler_47.dll";
    HMODULE pinned = nullptr;
    procs.status = LoadAndPinSystemDll(kSuffix, sizeof(kSuffix), &pinned);
    if (FAILED(procs.status) || !pinned) {
        return procs;
    }

    procs.compile = std::bit_cast<PfnD3DCompile>(GetProcAddress(pinned, "D3DCompile"));
    procs.status = procs.compile ? S_OK : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    return procs;
}

const SystemD3DCompilerProcs& GetD3DCompilerProcs() noexcept
{
    static const SystemD3DCompilerProcs procs = LoadSystemD3DCompilerProcs();
    return procs;
}

HRESULT CompileHlslDynamic(const char* source, size_t sourceLength,
                           const char* target, std::vector<uint8_t>& outBytecode) noexcept
{
    outBytecode.clear();
    if (!source || sourceLength == 0u || !target) {
        return E_INVALIDARG;
    }
    const auto& procs = GetD3DCompilerProcs();
    if (FAILED(procs.status) || !procs.compile) {
        return FAILED(procs.status) ? procs.status : E_FAIL;
    }

    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> errors;
    constexpr UINT kFlags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS;
    const HRESULT hr = procs.compile(
        source, sourceLength, nullptr, nullptr, nullptr,
        "main", target, kFlags, 0u,
        code.GetAddressOf(), errors.GetAddressOf());
    if (FAILED(hr)) {
        return hr;
    }
    if (!code || code->GetBufferSize() == 0u) {
        return E_FAIL;
    }
    try {
        const auto* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
        outBytecode.assign(bytes, bytes + code->GetBufferSize());
    } catch (...) {
        outBytecode.clear();
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

HRESULT SerializeRootSignatureDynamic(const D3D12_ROOT_SIGNATURE_DESC& desc10,
                                      std::vector<uint8_t>& outBlob) noexcept
{
    outBlob.clear();
    const auto& procs = GetD3D12SerializeProcs();
    if (FAILED(procs.status)) {
        return procs.status;
    }

    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> errorBlob;
    HRESULT hr = E_FAIL;
    if (procs.serializeVersioned) {
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC vdesc{};
        vdesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        vdesc.Desc_1_0 = desc10;
        hr = procs.serializeVersioned(&vdesc, blob.GetAddressOf(), errorBlob.GetAddressOf());
    } else if (procs.serializeV1) {
        hr = procs.serializeV1(&desc10, D3D_ROOT_SIGNATURE_VERSION_1_0,
                               blob.GetAddressOf(), errorBlob.GetAddressOf());
    }
    if (FAILED(hr) || !blob) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    try {
        const auto* bytes = static_cast<const uint8_t*>(blob->GetBufferPointer());
        outBlob.assign(bytes, bytes + blob->GetBufferSize());
    } catch (...) {
        outBlob.clear();
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

constexpr char kHudVertexShaderHlsl[] = R"(
cbuffer ScreenParams : register(b0)
{
    float2 gInvHalfScreen;
    float  gOutputMode;
    float  gSdrWhiteNits;
};

struct VsInput
{
    float2 posPx : POSITION;
    float4 color : COLOR;
};

struct VsOutput
{
    float4 pos   : SV_POSITION;
    float4 color : COLOR;
};

VsOutput main(VsInput input)
{
    VsOutput output;
    output.pos = float4(
        input.posPx.x * gInvHalfScreen.x - 1.0f,
        1.0f - input.posPx.y * gInvHalfScreen.y,
        0.0f,
        1.0f);
    output.color = input.color;
    return output;
}
)";

constexpr char kHudPixelShaderHlsl[] = R"(
cbuffer ScreenParams : register(b0)
{
    float2 gInvHalfScreen;
    float  gOutputMode;
    float  gSdrWhiteNits;
};

struct PsInput
{
    float4 pos   : SV_POSITION;
    float4 color : COLOR;
};

float3 SrgbToLinear(float3 c)
{
    c = saturate(c);
    float3 lo = c / 12.92f;
    float3 hi = pow(abs((c + 0.055f) / 1.055f), 2.4f);
    return lerp(hi, lo, step(c, 0.04045f));
}

float3 Rec709ToRec2020(float3 c)
{
    return float3(
        0.6274039f * c.r + 0.3292830f * c.g + 0.0433131f * c.b,
        0.0690973f * c.r + 0.9195404f * c.g + 0.0113623f * c.b,
        0.0163914f * c.r + 0.0880133f * c.g + 0.8955953f * c.b);
}

float3 LinearNormToPq(float3 lin)
{
    const float m1 = 0.1593017578125f;
    const float m2 = 78.84375f;
    const float c1 = 0.8359375f;
    const float c2 = 18.8515625f;
    const float c3 = 18.6875f;
    float3 y = pow(abs(saturate(lin)), m1);
    float3 num = c1 + c2 * y;
    float3 den = 1.0f + c3 * y;
    return saturate(pow(abs(num / den), m2));
}

float4 main(PsInput input) : SV_TARGET
{
    if (gOutputMode < 0.5f) {
        return input.color;
    }
    float3 lin709 = SrgbToLinear(input.color.rgb);
    if (gOutputMode < 1.5f) {
        return float4(lin709, input.color.a);
    }
    if (gOutputMode < 2.5f) {
        return float4(lin709 * (gSdrWhiteNits / 80.0f), input.color.a);
    }
    float3 lin2020 = max(Rec709ToRec2020(lin709), 0.0f);
    float3 pq = LinearNormToPq(lin2020 * (gSdrWhiteNits / 10000.0f));
    return float4(pq, input.color.a);
}
)";

constexpr uint32_t PackRgba8(uint8_t r, uint8_t g, uint8_t b, uint8_t a) noexcept
{
    return static_cast<uint32_t>(r) |
           (static_cast<uint32_t>(g) << 8u) |
           (static_cast<uint32_t>(b) << 16u) |
           (static_cast<uint32_t>(a) << 24u);
}

// Embedded 5x7 ASCII bitmap font for printable characters 0x20 (' ') .. 0x7E ('~').
// Each entry is 7 rows; bit 4 (0x10) is the leftmost pixel, bit 0 (0x01) is the rightmost pixel.
constexpr std::array<std::array<uint8_t, 7>, 95> kFont5x7 = {{
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, // 0x20 ' '
    {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04}, // 0x21 '!'
    {0x0A, 0x0A, 0x0A, 0x00, 0x00, 0x00, 0x00}, // 0x22 '"'
    {0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A}, // 0x23 '#'
    {0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04}, // 0x24 '$'
    {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03}, // 0x25 '%'
    {0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D}, // 0x26 '&'
    {0x04, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00}, // 0x27 '''
    {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02}, // 0x28 '('
    {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08}, // 0x29 ')'
    {0x00, 0x04, 0x15, 0x0E, 0x15, 0x04, 0x00}, // 0x2A '*'
    {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00}, // 0x2B '+'
    {0x00, 0x00, 0x00, 0x00, 0x04, 0x04, 0x08}, // 0x2C ','
    {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}, // 0x2D '-'
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}, // 0x2E '.'
    {0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x00}, // 0x2F '/'
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, // 0x30 '0'
    {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}, // 0x31 '1'
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, // 0x32 '2'
    {0x0E, 0x11, 0x01, 0x06, 0x01, 0x11, 0x0E}, // 0x33 '3'
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, // 0x34 '4'
    {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}, // 0x35 '5'
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, // 0x36 '6'
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, // 0x37 '7'
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, // 0x38 '8'
    {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}, // 0x39 '9'
    {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00}, // 0x3A ':'
    {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x08}, // 0x3B ';'
    {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02}, // 0x3C '<'
    {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00}, // 0x3D '='
    {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08}, // 0x3E '>'
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04}, // 0x3F '?'
    {0x0E, 0x11, 0x17, 0x15, 0x17, 0x10, 0x0E}, // 0x40 '@'
    {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, // 0x41 'A'
    {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}, // 0x42 'B'
    {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, // 0x43 'C'
    {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E}, // 0x44 'D'
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, // 0x45 'E'
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}, // 0x46 'F'
    {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}, // 0x47 'G'
    {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, // 0x48 'H'
    {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, // 0x49 'I'
    {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}, // 0x4A 'J'
    {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, // 0x4B 'K'
    {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}, // 0x4C 'L'
    {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, // 0x4D 'M'
    {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}, // 0x4E 'N'
    {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, // 0x4F 'O'
    {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}, // 0x50 'P'
    {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, // 0x51 'Q'
    {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}, // 0x52 'R'
    {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, // 0x53 'S'
    {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, // 0x54 'T'
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, // 0x55 'U'
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}, // 0x56 'V'
    {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}, // 0x57 'W'
    {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}, // 0x58 'X'
    {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}, // 0x59 'Y'
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}, // 0x5A 'Z'
    {0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E}, // 0x5B '['
    {0x00, 0x10, 0x08, 0x04, 0x02, 0x01, 0x00}, // 0x5C '\\'
    {0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E}, // 0x5D ']'
    {0x04, 0x0A, 0x11, 0x00, 0x00, 0x00, 0x00}, // 0x5E '^'
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F}, // 0x5F '_'
    {0x08, 0x04, 0x02, 0x00, 0x00, 0x00, 0x00}, // 0x60 '`'
    {0x00, 0x00, 0x0E, 0x01, 0x0F, 0x11, 0x0F}, // 0x61 'a'
    {0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x1E}, // 0x62 'b'
    {0x00, 0x00, 0x0E, 0x10, 0x10, 0x11, 0x0E}, // 0x63 'c'
    {0x01, 0x01, 0x0D, 0x13, 0x11, 0x11, 0x0F}, // 0x64 'd'
    {0x00, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E}, // 0x65 'e'
    {0x06, 0x09, 0x08, 0x1C, 0x08, 0x08, 0x08}, // 0x66 'f'
    {0x00, 0x00, 0x0F, 0x11, 0x0F, 0x01, 0x0E}, // 0x67 'g'
    {0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x11}, // 0x68 'h'
    {0x04, 0x00, 0x0C, 0x04, 0x04, 0x04, 0x0E}, // 0x69 'i'
    {0x02, 0x00, 0x06, 0x02, 0x02, 0x12, 0x0C}, // 0x6A 'j'
    {0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12}, // 0x6B 'k'
    {0x0C, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, // 0x6C 'l'
    {0x00, 0x00, 0x1A, 0x15, 0x15, 0x15, 0x15}, // 0x6D 'm'
    {0x00, 0x00, 0x16, 0x19, 0x11, 0x11, 0x11}, // 0x6E 'n'
    {0x00, 0x00, 0x0E, 0x11, 0x11, 0x11, 0x0E}, // 0x6F 'o'
    {0x00, 0x00, 0x1E, 0x11, 0x1E, 0x10, 0x10}, // 0x70 'p'
    {0x00, 0x00, 0x0D, 0x13, 0x0F, 0x01, 0x01}, // 0x71 'q'
    {0x00, 0x00, 0x16, 0x19, 0x10, 0x10, 0x10}, // 0x72 'r'
    {0x00, 0x00, 0x0F, 0x10, 0x0E, 0x01, 0x1E}, // 0x73 's'
    {0x08, 0x08, 0x1C, 0x08, 0x08, 0x09, 0x06}, // 0x74 't'
    {0x00, 0x00, 0x11, 0x11, 0x11, 0x13, 0x0D}, // 0x75 'u'
    {0x00, 0x00, 0x11, 0x11, 0x11, 0x0A, 0x04}, // 0x76 'v'
    {0x00, 0x00, 0x11, 0x11, 0x15, 0x15, 0x0A}, // 0x77 'w'
    {0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11}, // 0x78 'x'
    {0x00, 0x00, 0x11, 0x11, 0x0F, 0x01, 0x0E}, // 0x79 'y'
    {0x00, 0x00, 0x1F, 0x02, 0x04, 0x08, 0x1F}, // 0x7A 'z'
    {0x02, 0x04, 0x04, 0x08, 0x04, 0x04, 0x02}, // 0x7B '{'
    {0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, // 0x7C '|'
    {0x08, 0x04, 0x04, 0x02, 0x04, 0x04, 0x08}, // 0x7D '}'
    {0x00, 0x08, 0x15, 0x02, 0x00, 0x00, 0x00}, // 0x7E '~'
}};

struct HudShaderBytecodeCache {
    SRWLOCK lock = SRWLOCK_INIT;
    bool ready = false;
    std::vector<uint8_t> vsBytecode;
    std::vector<uint8_t> psBytecode;
    std::vector<uint8_t> rootSigBlob;
};

HudShaderBytecodeCache& GetHudShaderBytecodeCache() noexcept
{
    static HudShaderBytecodeCache cache{};
    return cache;
}

HRESULT EnsureSharedHudShaderBlobs() noexcept
{
    auto& cache = GetHudShaderBytecodeCache();
    AcquireSRWLockShared(&cache.lock);
    const bool alreadyReady = cache.ready;
    ReleaseSRWLockShared(&cache.lock);
    if (alreadyReady) {
        return S_OK;
    }

    AcquireSRWLockExclusive(&cache.lock);
    HRESULT hr = S_OK;
    if (!cache.ready) {
        std::vector<uint8_t> vs;
        std::vector<uint8_t> ps;
        std::vector<uint8_t> rs;

        hr = CompileHlslDynamic(
            kHudVertexShaderHlsl, sizeof(kHudVertexShaderHlsl) - 1u, "vs_5_0", vs);
        if (SUCCEEDED(hr)) {
            hr = CompileHlslDynamic(
                kHudPixelShaderHlsl, sizeof(kHudPixelShaderHlsl) - 1u, "ps_5_0", ps);
        }
        if (SUCCEEDED(hr)) {
            D3D12_ROOT_PARAMETER param{};
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            param.Constants.ShaderRegister = 0u;
            param.Constants.RegisterSpace = 0u;
            param.Constants.Num32BitValues = 4u;
            param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_ROOT_SIGNATURE_DESC rsDesc{};
            rsDesc.NumParameters = 1u;
            rsDesc.pParameters = &param;
            rsDesc.NumStaticSamplers = 0u;
            rsDesc.pStaticSamplers = nullptr;
            rsDesc.Flags =
                D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
                D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
                D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;

            hr = SerializeRootSignatureDynamic(rsDesc, rs);
        }
        if (SUCCEEDED(hr)) {
            cache.vsBytecode = std::move(vs);
            cache.psBytecode = std::move(ps);
            cache.rootSigBlob = std::move(rs);
            cache.ready = true;
        }
    }
    ReleaseSRWLockExclusive(&cache.lock);
    return hr;
}

// Compile-time merged horizontal pixel runs for each 5x7 glyph (0x20..0x7E).
struct GlyphRuns {
    static constexpr UINT kMaxRuns = 21u;
    uint8_t count = 0u;
    uint16_t packed[kMaxRuns]{}; // (x0 & 7) | ((x1 & 7) << 3) | ((y0 & 7) << 6)
};

consteval std::array<GlyphRuns, 95> BuildGlyphRunTable()
{
    std::array<GlyphRuns, 95> table{};
    for (size_t g = 0u; g < 95u; ++g) {
        const auto& bitmap = kFont5x7[g];
        GlyphRuns entry{};
        for (UINT row = 0u; row < 7u; ++row) {
            const uint8_t bits = bitmap[row];
            if (bits == 0u) {
                continue;
            }
            UINT col = 0u;
            while (col < 5u) {
                if ((bits & static_cast<uint8_t>(1u << (4u - col))) == 0u) {
                    ++col;
                    continue;
                }
                const UINT runStart = col;
                while (col < 5u && (bits & static_cast<uint8_t>(1u << (4u - col))) != 0u) {
                    ++col;
                }
                entry.packed[entry.count++] = static_cast<uint16_t>(
                    runStart | (col << 3u) | (row << 6u));
            }
        }
        table[g] = entry;
    }
    return table;
}

constexpr std::array<GlyphRuns, 95> kGlyphRunTable = BuildGlyphRunTable();

double SanitizeMetric(double v, double maxVal) noexcept
{
    if (!std::isfinite(v) || v <= 0.0) {
        return 0.0;
    }
    if (v > maxVal) {
        return maxVal;
    }
    return v;
}

constexpr size_t kHudLineCap = 96u;

void AppendLiteral(char*& cur, char* end, const char* lit, size_t litLen) noexcept
{
    const size_t avail = static_cast<size_t>(end - cur);
    const size_t copyLen = (litLen < avail) ? litLen : avail;
    if (copyLen > 0u) {
        std::memcpy(cur, lit, copyLen);
        cur += copyLen;
    }
}

template<size_t N>
void AppendLiteral(char*& cur, char* end, const char (&lit)[N]) noexcept
{
    AppendLiteral(cur, end, lit, N - 1u);
}

void AppendFixed1(char*& cur, char* end, double val) noexcept
{
    const auto res = std::to_chars(cur, end, val, std::chars_format::fixed, 1);
    if (res.ec == std::errc{}) {
        cur = res.ptr;
    }
}

template<class UInt>
void AppendUInt(char*& cur, char* end, UInt val) noexcept
{
    const auto res = std::to_chars(cur, end, val);
    if (res.ec == std::errc{}) {
        cur = res.ptr;
    }
}

void FormatHudLinesInternal(const HudFrameStats& stats,
                            char (&line1)[kHudLineCap], size_t& outLen1,
                            char (&line2)[kHudLineCap], size_t& outLen2) noexcept
{
    const double fps = SanitizeMetric(stats.fps, 9999.9);
    const double frameMs = SanitizeMetric(stats.frameMs, 99999.9);

    {
        char* cur = line1;
        char* const end = line1 + (kHudLineCap - 1u);
        AppendLiteral(cur, end, "FPS: ");
        AppendFixed1(cur, end, fps);
        AppendLiteral(cur, end, " (");
        AppendFixed1(cur, end, frameMs);
        AppendLiteral(cur, end, "ms");
        if (std::isfinite(stats.cpuMs) && stats.cpuMs > 0.0) {
            const double cpuMs = SanitizeMetric(stats.cpuMs, 99999.9);
            AppendLiteral(cur, end, " CPU:");
            AppendFixed1(cur, end, cpuMs);
            AppendLiteral(cur, end, "ms");
        }
        if (std::isfinite(stats.gpuBusyPct) && stats.gpuBusyPct >= 0.0) {
            const double gpuPct = (stats.gpuBusyPct > 100.0) ? 100.0 : stats.gpuBusyPct;
            const uint32_t gpuPctInt = static_cast<uint32_t>(std::lround(gpuPct));
            AppendLiteral(cur, end, " GPU:");
            AppendUInt(cur, end, gpuPctInt);
            AppendLiteral(cur, end, "%");
        }
        if (stats.is3d) {
            AppendLiteral(cur, end, ") [3D]");
        } else {
            AppendLiteral(cur, end, ") [UI]");
        }
        *cur = '\0';
        outLen1 = static_cast<size_t>(cur - line1);
    }

    {
        char* cur = line2;
        char* const end = line2 + (kHudLineCap - 1u);
        AppendLiteral(cur, end, "Draws: ");
        AppendUInt(cur, end, stats.totalDraws);
        AppendLiteral(cur, end, " (GB:");
        AppendUInt(cur, end, stats.gbDraws);
        AppendLiteral(cur, end, " UI:");
        AppendUInt(cur, end, stats.uiDraws);
        AppendLiteral(cur, end, ") F:");
        AppendUInt(cur, end, static_cast<unsigned long long>(stats.frameIndex));
        *cur = '\0';
        outLen2 = static_cast<size_t>(cur - line2);
    }
}

void CopyFormattedLine(char* dst, size_t dstCap, const char* src, size_t srcLen) noexcept
{
    if (!dst || dstCap == 0u) {
        return;
    }
    const size_t copyLen = (srcLen < dstCap - 1u) ? srcLen : (dstCap - 1u);
    if (copyLen > 0u) {
        std::memcpy(dst, src, copyLen);
    }
    dst[copyLen] = '\0';
}

// Per-instance, per-slot vertex cache stored outside HudOverlay to keep hud_overlay.h unchanged.
// Eliminates redundant vertex generation and write-combined upload writes when HUD text/layout is unchanged,
// and supports tail-only updates when only trailing line2 characters (such as frameIndex) change.
struct SlotVertexCache {
    bool valid = false;
    bool is3d = false;
    UINT targetWidth = 0u;
    UINT targetHeight = 0u;
    uint8_t len1 = 0u;
    uint8_t len2 = 0u;
    uint8_t maxChars = 0u;
    UINT vertexCount = 0u;
    char line1[kHudLineCap]{};
    char line2[kHudLineCap]{};
    uint16_t line2CharVertStart[kHudLineCap]{};
};

struct OverlayInstanceCache {
    const HudOverlay* owner = nullptr;
    uint64_t lastUseSeq = 0u;
    uint64_t generation = 0u;
    DXGI_COLOR_SPACE_TYPE outputColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    bool hasExplicitColorSpace = false;
    SlotVertexCache slots[HudOverlay::kSlotCount]{};
};

struct OverlayCacheRegistry {
    static constexpr size_t kCapacity = 16u;
    SRWLOCK lock = SRWLOCK_INIT;
    uint64_t seq = 0u;
    OverlayInstanceCache entries[kCapacity]{};
};

OverlayCacheRegistry& GetOverlayCacheRegistry() noexcept
{
    static OverlayCacheRegistry registry{};
    return registry;
}

void InvalidateOverlayCache(const HudOverlay* owner) noexcept
{
    if (!owner) {
        return;
    }
    auto& reg = GetOverlayCacheRegistry();
    AcquireSRWLockExclusive(&reg.lock);
    for (auto& entry : reg.entries) {
        if (entry.owner == owner) {
            entry.owner = nullptr;
            entry.outputColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
            entry.hasExplicitColorSpace = false;
            ++entry.generation;
            for (auto& slot : entry.slots) {
                slot.valid = false;
            }
        }
    }
    ReleaseSRWLockExclusive(&reg.lock);
}

void QueryOverlayOutputScaling(const HudOverlay* owner,
                               DXGI_FORMAT concreteFormat,
                               float& outMode,
                               float& outSdrWhiteNits) noexcept
{
    bool hasExplicit = false;
    DXGI_COLOR_SPACE_TYPE cs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (owner) {
        auto& reg = GetOverlayCacheRegistry();
        AcquireSRWLockShared(&reg.lock);
        for (const auto& entry : reg.entries) {
            if (entry.owner == owner) {
                hasExplicit = entry.hasExplicitColorSpace;
                cs = entry.outputColorSpace;
                break;
            }
        }
        ReleaseSRWLockShared(&reg.lock);
    }

    if (concreteFormat == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        outMode = 2.0f;
        outSdrWhiteNits = (hasExplicit && cs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) ? 200.0f : 80.0f;
        return;
    }
    if (concreteFormat == DXGI_FORMAT_R10G10B10A2_UNORM) {
        if (hasExplicit &&
            (cs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
             cs == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020)) {
            outMode = 3.0f;
            outSdrWhiteNits = 200.0f;
            return;
        }
        outMode = 0.0f;
        outSdrWhiteNits = 80.0f;
        return;
    }
    if (concreteFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
        concreteFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
        outMode = 1.0f;
        outSdrWhiteNits = 80.0f;
        return;
    }
    outMode = 0.0f;
    outSdrWhiteNits = 80.0f;
}

struct HudRenderPlan {
    bool fullReuse = false;
    bool suffixOnly = false;
    size_t line2StartChar = 0u;
    UINT startVertOffset = 0u;
    UINT cachedVertexCount = 0u;
    uint64_t generation = 0u;
    std::array<uint16_t, kHudLineCap> line2CharVertStart{};
};

HudRenderPlan QueryOverlayRenderPlan(const HudOverlay* owner,
                                     UINT slot,
                                     UINT targetWidth,
                                     UINT targetHeight,
                                     bool is3d,
                                     const char (&line1)[kHudLineCap], size_t len1,
                                     const char (&line2)[kHudLineCap], size_t len2,
                                     size_t maxChars) noexcept
{
    HudRenderPlan plan{};
    if (!owner || slot >= HudOverlay::kSlotCount) {
        return plan;
    }
    auto& reg = GetOverlayCacheRegistry();
    AcquireSRWLockExclusive(&reg.lock);
    OverlayInstanceCache* found = nullptr;
    for (auto& entry : reg.entries) {
        if (entry.owner == owner) {
            found = &entry;
            break;
        }
    }
    if (found) {
        found->lastUseSeq = ++reg.seq;
        plan.generation = found->generation;
        const SlotVertexCache& s = found->slots[slot];
        if (s.valid &&
            s.vertexCount > 0u &&
            s.vertexCount <= HudOverlay::kMaxVerticesPerSlot &&
            s.targetWidth == targetWidth &&
            s.targetHeight == targetHeight &&
            s.is3d == is3d &&
            s.len1 == len1 &&
            std::memcmp(s.line1, line1, len1) == 0) {
            if (s.len2 == len2 && std::memcmp(s.line2, line2, len2) == 0) {
                plan.fullReuse = true;
                plan.cachedVertexCount = s.vertexCount;
            } else if (s.maxChars == maxChars && maxChars < kHudLineCap) {
                const size_t minLen2 = (len2 < s.len2) ? len2 : s.len2;
                size_t commonPrefix = 0u;
                while (commonPrefix < minLen2 && s.line2[commonPrefix] == line2[commonPrefix]) {
                    ++commonPrefix;
                }
                if (commonPrefix > 0u && s.line2CharVertStart[commonPrefix] <= s.vertexCount) {
                    plan.suffixOnly = true;
                    plan.line2StartChar = commonPrefix;
                    plan.startVertOffset = s.line2CharVertStart[commonPrefix];
                    std::memcpy(plan.line2CharVertStart.data(),
                                s.line2CharVertStart,
                                (commonPrefix + 1u) * sizeof(uint16_t));
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&reg.lock);
    return plan;
}

void CommitOverlaySlotCache(const HudOverlay* owner,
                            UINT slot,
                            UINT targetWidth,
                            UINT targetHeight,
                            bool is3d,
                            const char (&line1)[kHudLineCap], size_t len1,
                            const char (&line2)[kHudLineCap], size_t len2,
                            size_t maxChars,
                            UINT vertexCount,
                            const std::array<uint16_t, kHudLineCap>& line2CharVertStart,
                            uint64_t expectedGen,
                            bool hadExistingEntry) noexcept
{
    if (!owner || slot >= HudOverlay::kSlotCount ||
        len1 >= kHudLineCap || len2 >= kHudLineCap ||
        vertexCount == 0u || vertexCount > HudOverlay::kMaxVerticesPerSlot) {
        return;
    }
    auto& reg = GetOverlayCacheRegistry();
    AcquireSRWLockExclusive(&reg.lock);
    OverlayInstanceCache* target = nullptr;
    OverlayInstanceCache* lru = &reg.entries[0];
    for (auto& entry : reg.entries) {
        if (entry.owner == owner) {
            target = &entry;
            break;
        }
        if (entry.owner == nullptr && lru->owner != nullptr) {
            lru = &entry;
        } else if (entry.owner != nullptr && lru->owner != nullptr && entry.lastUseSeq < lru->lastUseSeq) {
            lru = &entry;
        }
    }
    if (!target) {
        if (hadExistingEntry) {
            // Entry was invalidated concurrently (e.g. Shutdown); do not resurrect.
            ReleaseSRWLockExclusive(&reg.lock);
            return;
        }
        target = lru;
        target->owner = owner;
        target->outputColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        target->hasExplicitColorSpace = false;
        ++target->generation;
        for (auto& s : target->slots) {
            s.valid = false;
        }
    } else if (hadExistingEntry && target->generation != expectedGen) {
        ReleaseSRWLockExclusive(&reg.lock);
        return;
    }

    target->lastUseSeq = ++reg.seq;
    SlotVertexCache& dst = target->slots[slot];
    dst.valid = true;
    dst.is3d = is3d;
    dst.targetWidth = targetWidth;
    dst.targetHeight = targetHeight;
    dst.len1 = static_cast<uint8_t>(len1);
    dst.len2 = static_cast<uint8_t>(len2);
    dst.maxChars = static_cast<uint8_t>(maxChars);
    dst.vertexCount = vertexCount;
    std::memcpy(dst.line1, line1, len1 + 1u);
    std::memcpy(dst.line2, line2, len2 + 1u);
    std::memcpy(dst.line2CharVertStart, line2CharVertStart.data(), (len2 + 1u) * sizeof(uint16_t));
    ReleaseSRWLockExclusive(&reg.lock);
}

struct HudLayoutMetrics {
    float s = 1.0f;
    float pillX0 = 0.0f;
    float pillY0 = 0.0f;
    float pillX1 = 0.0f;
    float pillY1 = 0.0f;
    float corner = 0.0f;
    float borderT = 0.0f;
    float accentW = 0.0f;
    float charAdvance = 0.0f;
    float textX = 0.0f;
    float line1Y = 0.0f;
    float line2Y = 0.0f;
};

HudLayoutMetrics ComputeHudLayout(UINT targetWidth, UINT targetHeight, size_t maxChars) noexcept
{
    // 2x at 1080p, 3x at 1440p, 4x at 4K, 1x on small diagnostic/test targets.
    UINT scale = 2u;
    if (targetWidth >= 3200u && targetHeight >= 1800u) {
        scale = 4u;
    } else if (targetWidth >= 2200u && targetHeight >= 1200u) {
        scale = 3u;
    } else if (targetWidth < 480u || targetHeight < 140u) {
        scale = 1u;
    }

    const float s = static_cast<float>(scale);
    const float marginX = 8.0f * s;
    const float marginY = 8.0f * s;
    const float accentW = 2.0f * s;
    const float padLeft = 6.0f * s + accentW;
    const float padRight = 6.0f * s;
    const float padY = 5.0f * s;
    const float charAdvance = 6.0f * s;
    const float charGap = 1.0f * s;
    const float lineHeight = 7.0f * s;
    const float lineGap = 4.0f * s;

    const float textW = static_cast<float>(maxChars) * charAdvance - charGap;
    HudLayoutMetrics m{};
    m.s = s;
    m.pillX0 = marginX;
    m.pillY0 = marginY;
    m.pillX1 = m.pillX0 + padLeft + textW + padRight;
    m.pillY1 = m.pillY0 + padY * 2.0f + lineHeight * 2.0f + lineGap;
    m.corner = 2.0f * s;
    m.borderT = static_cast<float>((std::max)(1u, scale / 2u));
    m.accentW = accentW;
    m.charAdvance = charAdvance;
    m.textX = m.pillX0 + padLeft;
    m.line1Y = m.pillY0 + padY;
    m.line2Y = m.line1Y + lineHeight + lineGap;
    return m;
}

// Stages vertex writes in L1 write-back stack memory and flushes contiguous bursts to
// write-combined upload heap memory via memcpy.
template<class VertexT>
class StagedWcWriter {
public:
    static constexpr UINT kVerticesPerQuad = 6u;
    static constexpr UINT kStageCapacity = 252u; // 42 quads * 6 verts = 3024 bytes on stack.

    StagedWcWriter(VertexT* dstBase, UINT startVert, UINT maxVerts) noexcept
        : dstBase_(dstBase)
        , maxVerts_(maxVerts)
        , committedVerts_(startVert)
    {
    }

    void PushQuad(float x0, float y0, float x1, float y1, uint32_t rgba) noexcept
    {
        if (committedVerts_ + stageCount_ + kVerticesPerQuad > maxVerts_) {
            return;
        }
        if (stageCount_ + kVerticesPerQuad > kStageCapacity) {
            Flush();
        }
        VertexT* v = stage_ + stageCount_;
        v[0] = {x0, y0, rgba};
        v[1] = {x1, y0, rgba};
        v[2] = {x0, y1, rgba};
        v[3] = {x1, y0, rgba};
        v[4] = {x1, y1, rgba};
        v[5] = {x0, y1, rgba};
        stageCount_ += kVerticesPerQuad;
    }

    UINT TotalVertices() const noexcept
    {
        return committedVerts_ + stageCount_;
    }

    void Flush() noexcept
    {
        if (stageCount_ > 0u) {
            std::memcpy(dstBase_ + committedVerts_,
                        stage_,
                        static_cast<size_t>(stageCount_) * sizeof(VertexT));
            committedVerts_ += stageCount_;
            stageCount_ = 0u;
        }
    }

private:
    VertexT* dstBase_ = nullptr;
    UINT maxVerts_ = 0u;
    UINT committedVerts_ = 0u;
    UINT stageCount_ = 0u;
    VertexT stage_[kStageCapacity]{};
};

template<class VertexT>
void EmitGlyphLine(StagedWcWriter<VertexT>& writer,
                   const char* text,
                   size_t startChar,
                   size_t len,
                   float startX,
                   float startY,
                   const float (&scaledCoord)[8],
                   float charAdvance,
                   uint32_t baseColor,
                   size_t highlightFrom,
                   uint32_t highlightColor,
                   uint16_t* outCharVertStart) noexcept
{
    for (size_t i = startChar; i < len; ++i) {
        if (outCharVertStart) {
            outCharVertStart[i] = static_cast<uint16_t>(writer.TotalVertices());
        }
        const unsigned char ch = static_cast<unsigned char>(text[i]);
        if (ch <= 0x20u || ch > 0x7Eu) {
            continue;
        }
        const GlyphRuns& glyph = kGlyphRunTable[ch - 0x20u];
        const uint32_t color = (i >= highlightFrom) ? highlightColor : baseColor;
        const float gx = startX + static_cast<float>(i) * charAdvance;
        const float s = scaledCoord[1];
        for (UINT r = 0u; r < glyph.count; ++r) {
            const uint16_t packed = glyph.packed[r];
            const float fx0 = gx + scaledCoord[packed & 7u];
            const float fx1 = gx + scaledCoord[(packed >> 3u) & 7u];
            const float fy0 = startY + scaledCoord[(packed >> 6u) & 7u];
            writer.PushQuad(fx0, fy0, fx1, fy0 + s, color);
        }
    }
    if (outCharVertStart) {
        outCharVertStart[len] = static_cast<uint16_t>(writer.TotalVertices());
    }
}

} // namespace

void SetHudOverlayOutputColorSpace(HudOverlay* overlay, DXGI_COLOR_SPACE_TYPE colorSpace) noexcept
{
    if (!overlay) {
        return;
    }
    auto& reg = GetOverlayCacheRegistry();
    AcquireSRWLockExclusive(&reg.lock);
    OverlayInstanceCache* target = nullptr;
    OverlayInstanceCache* lru = &reg.entries[0];
    for (auto& entry : reg.entries) {
        if (entry.owner == overlay) {
            target = &entry;
            break;
        }
        if (entry.owner == nullptr && lru->owner != nullptr) {
            lru = &entry;
        } else if (entry.owner != nullptr && lru->owner != nullptr && entry.lastUseSeq < lru->lastUseSeq) {
            lru = &entry;
        }
    }
    if (!target) {
        target = lru;
        target->owner = overlay;
        ++target->generation;
        for (auto& s : target->slots) {
            s.valid = false;
        }
    }
    target->lastUseSeq = ++reg.seq;
    target->outputColorSpace = colorSpace;
    target->hasExplicitColorSpace = true;
    ReleaseSRWLockExclusive(&reg.lock);
}

HudOverlay::~HudOverlay()
{
    Shutdown();
}

bool HudOverlay::IsEnabledFromEnv() noexcept
{
    const DWORD lastError = GetLastError();
    wchar_t buf[16]{};
    const DWORD len = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_HUD_OVERLAY", buf, static_cast<DWORD>(std::size(buf)));
    SetLastError(lastError);
    if (len == 0u || len >= std::size(buf)) {
        return true; // Default enabled when unset.
    }
    return !(len == 1u && buf[0] == L'0');
}

DXGI_FORMAT HudOverlay::NormalizeRtvFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

void HudOverlay::FormatHudLines(const HudFrameStats& stats,
                                char* line1, size_t line1Cap,
                                char* line2, size_t line2Cap) noexcept
{
    char tmp1[kHudLineCap]{};
    char tmp2[kHudLineCap]{};
    size_t len1 = 0u;
    size_t len2 = 0u;
    FormatHudLinesInternal(stats, tmp1, len1, tmp2, len2);
    CopyFormattedLine(line1, line1Cap, tmp1, len1);
    CopyFormattedLine(line2, line2Cap, tmp2, len2);
}

HRESULT HudOverlay::Initialize(ID3D12Device* device) noexcept
{
    if (!device) {
        return E_INVALIDARG;
    }
    if (initialized_ && device_.Get() == device) {
        return S_OK;
    }
    if (initFailed_ && device_.Get() == device) {
        return E_FAIL;
    }
    if (initialized_ || device_) {
        Shutdown();
    }
    InvalidateOverlayCache(this);

    device_ = device;
    initFailed_ = false;

    HRESULT hr = EnsureSharedHudShaderBlobs();
    if (SUCCEEDED(hr)) {
        const auto& shaderCache = GetHudShaderBytecodeCache();
        hr = device->CreateRootSignature(
            0u,
            shaderCache.rootSigBlob.data(),
            shaderCache.rootSigBlob.size(),
            IID_PPV_ARGS(rootSignature_.GetAddressOf()));
    }

    if (SUCCEEDED(hr)) {
        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_UPLOAD;
        heapProps.CreationNodeMask = 1u;
        heapProps.VisibleNodeMask = 1u;

        D3D12_RESOURCE_DESC vbDesc{};
        vbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        vbDesc.Width = static_cast<UINT64>(kSlotCount) * kMaxVerticesPerSlot * sizeof(HudVertex);
        vbDesc.Height = 1u;
        vbDesc.DepthOrArraySize = 1u;
        vbDesc.MipLevels = 1u;
        vbDesc.Format = DXGI_FORMAT_UNKNOWN;
        vbDesc.SampleDesc = {1u, 0u};
        vbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        hr = device->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_NONE, &vbDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(uploadVb_.GetAddressOf()));
    }

    if (SUCCEEDED(hr)) {
        const D3D12_RANGE noRead{0u, 0u};
        void* mapped = nullptr;
        hr = uploadVb_->Map(0u, &noRead, &mapped);
        if (SUCCEEDED(hr) && mapped) {
            mappedVerts_ = static_cast<HudVertex*>(mapped);
            vbGpuAddress_ = uploadVb_->GetGPUVirtualAddress();
        } else if (SUCCEEDED(hr)) {
            hr = E_FAIL;
        }
    }

    if (FAILED(hr)) {
        ComPtr<ID3D12Device> failedDevice = device_;
        Shutdown();
        device_ = std::move(failedDevice);
        initFailed_ = true;
        return hr;
    }

    initialized_ = true;
    return S_OK;
}

void HudOverlay::Shutdown() noexcept
{
    if (initialized_ || device_ || initFailed_) {
        InvalidateOverlayCache(this);
    }
    if (uploadVb_ && mappedVerts_) {
        uploadVb_->Unmap(0u, nullptr);
    }
    mappedVerts_ = nullptr;
    vbGpuAddress_ = 0u;
    psoCache_.clear();
    uploadVb_.Reset();
    rootSignature_.Reset();
    vsBytecode_.clear();
    psBytecode_.clear();
    device_.Reset();
    initialized_ = false;
    initFailed_ = false;
}

void HudOverlay::DetachResourcesOnAbandon() noexcept
{
    if (initialized_ || device_ || initFailed_) {
        InvalidateOverlayCache(this);
    }
    mappedVerts_ = nullptr;
    vbGpuAddress_ = 0u;
    for (auto& entry : psoCache_) {
        static_cast<void>(entry.pso.Detach());
    }
    psoCache_.clear();
    static_cast<void>(uploadVb_.Detach());
    static_cast<void>(rootSignature_.Detach());
    static_cast<void>(device_.Detach());
    vsBytecode_.clear();
    psBytecode_.clear();
    initialized_ = false;
    initFailed_ = false;
}

HRESULT HudOverlay::EnsurePsoForFormat(DXGI_FORMAT concreteFormat, ID3D12PipelineState** outPso) noexcept
{
    if (!outPso) {
        return E_INVALIDARG;
    }
    *outPso = nullptr;
    if (!initialized_ || !device_ || !rootSignature_ || concreteFormat == DXGI_FORMAT_UNKNOWN) {
        return E_INVALIDARG;
    }

    for (const auto& entry : psoCache_) {
        if (entry.format == concreteFormat) {
            *outPso = entry.pso.Get();
            return S_OK;
        }
    }

    static constexpr D3D12_INPUT_ELEMENT_DESC kInputElements[] = {
        {"POSITION", 0u, DXGI_FORMAT_R32G32_FLOAT, 0u, 0u, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
        {"COLOR", 0u, DXGI_FORMAT_R8G8B8A8_UNORM, 0u, 8u, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
    };

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = rootSignature_.Get();
    const auto& shaderCache = GetHudShaderBytecodeCache();
    if (!shaderCache.ready || shaderCache.vsBytecode.empty() || shaderCache.psBytecode.empty()) {
        return E_FAIL;
    }
    psoDesc.VS = {shaderCache.vsBytecode.data(), shaderCache.vsBytecode.size()};
    psoDesc.PS = {shaderCache.psBytecode.data(), shaderCache.psBytecode.size()};

    psoDesc.BlendState.AlphaToCoverageEnable = FALSE;
    psoDesc.BlendState.IndependentBlendEnable = FALSE;
    auto& rtBlend = psoDesc.BlendState.RenderTarget[0];
    rtBlend.BlendEnable = TRUE;
    rtBlend.LogicOpEnable = FALSE;
    rtBlend.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    rtBlend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    rtBlend.BlendOp = D3D12_BLEND_OP_ADD;
    rtBlend.SrcBlendAlpha = D3D12_BLEND_ONE;
    rtBlend.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    rtBlend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rtBlend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    psoDesc.SampleMask = UINT_MAX;

    psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    psoDesc.RasterizerState.FrontCounterClockwise = FALSE;
    psoDesc.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
    psoDesc.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
    psoDesc.RasterizerState.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
    psoDesc.RasterizerState.DepthClipEnable = TRUE;
    psoDesc.RasterizerState.MultisampleEnable = FALSE;
    psoDesc.RasterizerState.AntialiasedLineEnable = FALSE;
    psoDesc.RasterizerState.ForcedSampleCount = 0u;
    psoDesc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

    psoDesc.DepthStencilState.DepthEnable = FALSE;
    psoDesc.DepthStencilState.StencilEnable = FALSE;

    psoDesc.InputLayout = {kInputElements, static_cast<UINT>(std::size(kInputElements))};
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 1u;
    psoDesc.RTVFormats[0] = concreteFormat;
    psoDesc.DSVFormat = DXGI_FORMAT_UNKNOWN;
    psoDesc.SampleDesc = {1u, 0u};

    ComPtr<ID3D12PipelineState> pso;
    const HRESULT hr = device_->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(pso.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }

    try {
        if (psoCache_.capacity() < 6u) {
            psoCache_.reserve(6u);
        }
        psoCache_.push_back(FormatPsoEntry{concreteFormat, pso});
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    *outPso = psoCache_.back().pso.Get();
    return S_OK;
}

UINT HudOverlay::BuildHudVertices(HudVertex* outVerts, UINT maxVerts,
                                  UINT targetWidth, UINT targetHeight,
                                  const HudFrameStats& stats) const noexcept
{
    if (!outVerts || maxVerts < kVerticesPerQuad || targetWidth == 0u || targetHeight == 0u) {
        return 0u;
    }

    char line1[kHudLineCap]{};
    char line2[kHudLineCap]{};
    size_t len1 = 0u;
    size_t len2 = 0u;
    FormatHudLinesInternal(stats, line1, len1, line2, len2);
    const size_t maxChars = (std::max)(len1, len2);
    if (maxChars == 0u) {
        return 0u;
    }

    const HudLayoutMetrics m = ComputeHudLayout(targetWidth, targetHeight, maxChars);
    const float scaledCoord[8]{
        0.0f, m.s, 2.0f * m.s, 3.0f * m.s, 4.0f * m.s, 5.0f * m.s, 6.0f * m.s, 7.0f * m.s
    };

    constexpr uint32_t bgColor = PackRgba8(10u, 14u, 22u, 204u);
    constexpr uint32_t borderColor = PackRgba8(72u, 98u, 132u, 210u);
    const uint32_t accentColor = stats.is3d
        ? PackRgba8(64u, 226u, 255u, 245u)
        : PackRgba8(255u, 200u, 72u, 245u);
    constexpr uint32_t line1Color = PackRgba8(248u, 252u, 255u, 255u);
    const uint32_t tagColor = stats.is3d
        ? PackRgba8(104u, 244u, 255u, 255u)
        : PackRgba8(255u, 224u, 108u, 255u);
    constexpr uint32_t line2Color = PackRgba8(226u, 238u, 250u, 255u);

    StagedWcWriter<HudVertex> writer(outVerts, 0u, maxVerts);

    // Chamfered semi-transparent dark pill background (3 non-overlapping quads).
    writer.PushQuad(m.pillX0 + m.corner, m.pillY0, m.pillX1 - m.corner, m.pillY0 + m.corner, bgColor);
    writer.PushQuad(m.pillX0, m.pillY0 + m.corner, m.pillX1, m.pillY1 - m.corner, bgColor);
    writer.PushQuad(m.pillX0 + m.corner, m.pillY1 - m.corner, m.pillX1 - m.corner, m.pillY1, bgColor);

    // Subtle top, bottom, right border + left mode accent bar.
    writer.PushQuad(m.pillX0 + m.corner, m.pillY0, m.pillX1 - m.corner, m.pillY0 + m.borderT, borderColor);
    writer.PushQuad(m.pillX0 + m.corner, m.pillY1 - m.borderT, m.pillX1 - m.corner, m.pillY1, borderColor);
    writer.PushQuad(m.pillX1 - m.borderT, m.pillY0 + m.corner, m.pillX1, m.pillY1 - m.corner, borderColor);
    writer.PushQuad(m.pillX0, m.pillY0 + m.corner, m.pillX0 + m.accentW, m.pillY1 - m.corner, accentColor);

    // Highlight the trailing "[3D]" or "[UI]" badge on Line 1.
    size_t badgeStart = len1;
    for (size_t i = len1; i > 0u;) {
        --i;
        if (line1[i] == '[') {
            badgeStart = i;
            break;
        }
    }

    EmitGlyphLine(writer, line1, 0u, len1, m.textX, m.line1Y, scaledCoord, m.charAdvance,
                  line1Color, badgeStart, tagColor, nullptr);
    EmitGlyphLine(writer, line2, 0u, len2, m.textX, m.line2Y, scaledCoord, m.charAdvance,
                  line2Color, len2, line2Color, nullptr);
    writer.Flush();

    return writer.TotalVertices();
}

HRESULT HudOverlay::Render(ID3D12Device* device,
                           ID3D12GraphicsCommandList* commands,
                           D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                           UINT targetWidth,
                           UINT targetHeight,
                           DXGI_FORMAT rtvFormat,
                           UINT slotIndex,
                           const HudFrameStats& stats) noexcept
{
    if (!device || !commands || targetWidth == 0u || targetHeight == 0u) {
        return E_INVALIDARG;
    }

    const DXGI_FORMAT concreteFormat = NormalizeRtvFormat(rtvFormat);
    if (concreteFormat == DXGI_FORMAT_UNKNOWN) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    if (!initialized_ || device_.Get() != device) {
        const HRESULT hr = Initialize(device);
        if (FAILED(hr)) {
            return hr;
        }
    }
    if (!mappedVerts_ || vbGpuAddress_ == 0u) {
        return E_FAIL;
    }

    ID3D12PipelineState* pso = nullptr;
    const HRESULT hr = EnsurePsoForFormat(concreteFormat, &pso);
    if (FAILED(hr) || !pso) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    const UINT slot = slotIndex % kSlotCount;
    HudVertex* slotVerts = mappedVerts_ + static_cast<size_t>(slot) * kMaxVerticesPerSlot;

    char line1[kHudLineCap]{};
    char line2[kHudLineCap]{};
    size_t len1 = 0u;
    size_t len2 = 0u;
    FormatHudLinesInternal(stats, line1, len1, line2, len2);
    const size_t maxChars = (std::max)(len1, len2);
    if (maxChars == 0u) {
        return S_OK;
    }

    HudRenderPlan plan = QueryOverlayRenderPlan(
        this, slot, targetWidth, targetHeight, stats.is3d, line1, len1, line2, len2, maxChars);

    UINT vertexCount = 0u;
    if (plan.fullReuse) {
        vertexCount = plan.cachedVertexCount;
    } else {
        const HudLayoutMetrics m = ComputeHudLayout(targetWidth, targetHeight, maxChars);
        const float scaledCoord[8]{
            0.0f, m.s, 2.0f * m.s, 3.0f * m.s, 4.0f * m.s, 5.0f * m.s, 6.0f * m.s, 7.0f * m.s
        };
        constexpr uint32_t bgColor = PackRgba8(10u, 14u, 22u, 204u);
        constexpr uint32_t borderColor = PackRgba8(72u, 98u, 132u, 210u);
        const uint32_t accentColor = stats.is3d
            ? PackRgba8(64u, 226u, 255u, 245u)
            : PackRgba8(255u, 200u, 72u, 245u);
        constexpr uint32_t line1Color = PackRgba8(248u, 252u, 255u, 255u);
        const uint32_t tagColor = stats.is3d
            ? PackRgba8(104u, 244u, 255u, 255u)
            : PackRgba8(255u, 224u, 108u, 255u);
        constexpr uint32_t line2Color = PackRgba8(226u, 238u, 250u, 255u);

        const UINT startVert = plan.suffixOnly ? plan.startVertOffset : 0u;
        const size_t line2Start = plan.suffixOnly ? plan.line2StartChar : 0u;
        StagedWcWriter<HudVertex> writer(slotVerts, startVert, kMaxVerticesPerSlot);

        if (!plan.suffixOnly) {
            writer.PushQuad(m.pillX0 + m.corner, m.pillY0, m.pillX1 - m.corner, m.pillY0 + m.corner, bgColor);
            writer.PushQuad(m.pillX0, m.pillY0 + m.corner, m.pillX1, m.pillY1 - m.corner, bgColor);
            writer.PushQuad(m.pillX0 + m.corner, m.pillY1 - m.corner, m.pillX1 - m.corner, m.pillY1, bgColor);

            writer.PushQuad(m.pillX0 + m.corner, m.pillY0, m.pillX1 - m.corner, m.pillY0 + m.borderT, borderColor);
            writer.PushQuad(m.pillX0 + m.corner, m.pillY1 - m.borderT, m.pillX1 - m.corner, m.pillY1, borderColor);
            writer.PushQuad(m.pillX1 - m.borderT, m.pillY0 + m.corner, m.pillX1, m.pillY1 - m.corner, borderColor);
            writer.PushQuad(m.pillX0, m.pillY0 + m.corner, m.pillX0 + m.accentW, m.pillY1 - m.corner, accentColor);

            size_t badgeStart = len1;
            for (size_t i = len1; i > 0u;) {
                --i;
                if (line1[i] == '[') {
                    badgeStart = i;
                    break;
                }
            }

            EmitGlyphLine(writer, line1, 0u, len1, m.textX, m.line1Y, scaledCoord, m.charAdvance,
                          line1Color, badgeStart, tagColor, nullptr);
        }

        EmitGlyphLine(writer, line2, line2Start, len2, m.textX, m.line2Y, scaledCoord, m.charAdvance,
                      line2Color, len2, line2Color, plan.line2CharVertStart.data());
        writer.Flush();
        vertexCount = writer.TotalVertices();

        CommitOverlaySlotCache(
            this, slot, targetWidth, targetHeight, stats.is3d,
            line1, len1, line2, len2, maxChars,
            vertexCount, plan.line2CharVertStart,
            plan.generation, plan.generation != 0u);
    }

    if (vertexCount == 0u) {
        return S_OK;
    }

    const D3D12_VIEWPORT viewport{
        0.0f, 0.0f,
        static_cast<float>(targetWidth),
        static_cast<float>(targetHeight),
        0.0f, 1.0f
    };
    const D3D12_RECT scissor{
        0, 0,
        static_cast<LONG>(targetWidth),
        static_cast<LONG>(targetHeight)
    };
    float outputMode = 0.0f;
    float sdrWhiteNits = 80.0f;
    QueryOverlayOutputScaling(this, concreteFormat, outputMode, sdrWhiteNits);
    const float screenParams[4]{
        2.0f / static_cast<float>(targetWidth),
        2.0f / static_cast<float>(targetHeight),
        outputMode,
        sdrWhiteNits
    };

    D3D12_VERTEX_BUFFER_VIEW vbv{};
    vbv.BufferLocation = vbGpuAddress_ +
        static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(slot) * kMaxVerticesPerSlot * sizeof(HudVertex);
    vbv.SizeInBytes = vertexCount * static_cast<UINT>(sizeof(HudVertex));
    vbv.StrideInBytes = static_cast<UINT>(sizeof(HudVertex));

    commands->OMSetRenderTargets(1u, &rtv, FALSE, nullptr);
    commands->RSSetViewports(1u, &viewport);
    commands->RSSetScissorRects(1u, &scissor);
    commands->SetPipelineState(pso);
    commands->SetGraphicsRootSignature(rootSignature_.Get());
    commands->SetGraphicsRoot32BitConstants(0u, 4u, screenParams, 0u);
    commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commands->IASetVertexBuffers(0u, 1u, &vbv);
    commands->DrawInstanced(vertexCount, 1u, 0u, 0u);

    return S_OK;
}

} // namespace pc_compat
