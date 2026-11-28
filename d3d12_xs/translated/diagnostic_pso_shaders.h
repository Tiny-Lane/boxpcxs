#pragma once

#include "diagnostic_pso_formats.h"

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace pc_compat {
namespace diagnostic_pso_detail {

template <size_t Capacity>
struct CachedShader {
    HRESULT result = E_FAIL;
    size_t size = 0;
    std::array<uint8_t, Capacity> bytes{};
};

inline decltype(&D3DCompile) LoadSystemD3DCompile() noexcept
{
    static const auto fn = []() noexcept -> decltype(&D3DCompile) {
        wchar_t sysDir[MAX_PATH]{};
        const UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
        if (len == 0u || len + 20u >= MAX_PATH) {
            return nullptr;
        }
        std::wstring path(sysDir, len);
        path += L"\\d3dcompiler_47.dll";
        HMODULE mod = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!mod) {
            return nullptr;
        }
        return reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(mod, "D3DCompile"));
    }();
    return fn;
}

template <size_t Capacity>
inline CachedShader<Capacity> CompileShader(
    const char* source,
    size_t sourceLen,
    const char* target,
    UINT flags) noexcept
{
    CachedShader<Capacity> out{};
    const auto compileFn = LoadSystemD3DCompile();
    if (!compileFn) {
        out.result = HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
        return out;
    }
    Microsoft::WRL::ComPtr<ID3DBlob> code;
    Microsoft::WRL::ComPtr<ID3DBlob> errors;
    out.result = compileFn(
        source, sourceLen, nullptr, nullptr, nullptr,
        "main", target, flags, 0u, &code, &errors);
    if (FAILED(out.result) || !code) {
        if (SUCCEEDED(out.result)) {
            out.result = E_FAIL;
        }
        return out;
    }
    const size_t sz = code->GetBufferSize();
    if (sz == 0u || sz > Capacity) {
        out.result = E_OUTOFMEMORY;
        return out;
    }
    std::memcpy(out.bytes.data(), code->GetBufferPointer(), sz);
    out.size = sz;
    return out;
}

using CachedDiagnosticPsShader = CachedShader<8192>;

inline std::string BuildTypedPlaceholderPixelShaderSource(uint16_t psOutputMask)
{
    if (psOutputMask == 0u) {
        return {};
    }
    if (psOutputMask == static_cast<uint16_t>(DiagnosticRtvComponentClass::Float)) {
        return "float4 main() : SV_Target0\n{\n    return float4(0.0, 0.0, 0.0, 1.0);\n}\n";
    }
    std::string src;
    src.reserve(512u);
    src += "struct PsOut\n{\n";
    char line[96]{};
    for (UINT i = 0u; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        const auto cls = static_cast<DiagnosticRtvComponentClass>((psOutputMask >> (i * 2u)) & 0x3u);
        if (cls == DiagnosticRtvComponentClass::Float) {
            std::snprintf(line, sizeof(line), "    float4 t%u : SV_Target%u;\n", i, i);
            src += line;
        } else if (cls == DiagnosticRtvComponentClass::Uint) {
            std::snprintf(line, sizeof(line), "    uint4 t%u : SV_Target%u;\n", i, i);
            src += line;
        } else if (cls == DiagnosticRtvComponentClass::Sint) {
            std::snprintf(line, sizeof(line), "    int4 t%u : SV_Target%u;\n", i, i);
            src += line;
        }
    }
    src += "};\n\nPsOut main()\n{\n    PsOut o;\n";
    for (UINT i = 0u; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        const auto cls = static_cast<DiagnosticRtvComponentClass>((psOutputMask >> (i * 2u)) & 0x3u);
        if (cls == DiagnosticRtvComponentClass::Float) {
            std::snprintf(line, sizeof(line), "    o.t%u = float4(0.0, 0.0, 0.0, 1.0);\n", i);
            src += line;
        } else if (cls == DiagnosticRtvComponentClass::Uint) {
            std::snprintf(line, sizeof(line), "    o.t%u = uint4(0u, 0u, 0u, 0u);\n", i);
            src += line;
        } else if (cls == DiagnosticRtvComponentClass::Sint) {
            std::snprintf(line, sizeof(line), "    o.t%u = int4(0, 0, 0, 0);\n", i);
            src += line;
        }
    }
    src += "    return o;\n}\n";
    return src;
}

inline std::shared_ptr<const CachedDiagnosticPsShader> GetOrCompileDiagnosticPlaceholderPs(
    uint16_t psOutputMask) noexcept
{
    if (psOutputMask == 0u) {
        return nullptr;
    }
    struct Cache {
        std::mutex mutex;
        std::unordered_map<uint16_t, std::shared_ptr<const CachedDiagnosticPsShader>> shaders;
    };
    static Cache* s_cache = new Cache();

    {
        std::lock_guard<std::mutex> lock(s_cache->mutex);
        const auto it = s_cache->shaders.find(psOutputMask);
        if (it != s_cache->shaders.end()) {
            return it->second;
        }
    }

    try {
        const std::string source = BuildTypedPlaceholderPixelShaderSource(psOutputMask);
        if (source.empty()) {
            return nullptr;
        }
        auto compiled = std::make_shared<CachedDiagnosticPsShader>(
            CompileShader<8192>(
                source.data(), source.size(), "ps_5_0",
                D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS));
        std::lock_guard<std::mutex> lock(s_cache->mutex);
        auto [it, inserted] = s_cache->shaders.emplace(psOutputMask, std::move(compiled));
        return it->second;
    } catch (...) {
        return nullptr;
    }
}

} // namespace diagnostic_pso_detail

// Diagnostic / placeholder graphics PSO replacement that matches the exact
// active RTV signature:
//   - Sets PS = {} when NumRenderTargets == 0 or all active RTV slots are
//     DXGI_FORMAT_UNKNOWN (eliminates D3D12 Debug Layer WARNING #679).
//   - Emits matching float4 / uint4 / int4 SV_Target outputs per active slot
//     (eliminates D3D12 Debug Layer WARNING #677 on integer RTVs).
// Uses dynamic System32 d3dcompiler_47.dll loading (zero static imports).
inline HRESULT CreateDiagnosticGraphicsReplacement(
    ID3D12Device* device,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& original,
    REFIID iid,
    void** out) noexcept
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!device || !original.pRootSignature) {
        return E_INVALIDARG;
    }

    constexpr char kVertexSource[] = R"hlsl(
float4 main(uint vertexID : SV_VertexID) : SV_Position
{
    uint corner = vertexID % 3u;
    return float4(corner == 2u ? 3.0 : -1.0,
                  corner == 1u ? -3.0 : 1.0, 0.5, 1.0);
}
)hlsl";
    static const auto vertex = diagnostic_pso_detail::CompileShader<4096>(
        kVertexSource, sizeof(kVertexSource) - 1u, "vs_5_0",
        D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS);
    if (FAILED(vertex.result)) {
        return vertex.result;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC replacement = original;
    replacement.VS = {vertex.bytes.data(), vertex.size};
    replacement.PS = {};
    replacement.DS = {};
    replacement.HS = {};
    replacement.GS = {};
    replacement.InputLayout = {};
    replacement.StreamOutput = {};
    replacement.CachedPSO = {};
    NormalizeUnusedDiagnosticDsvFormat(replacement);

    const uint16_t psOutputMask = ComputeDiagnosticPsOutputSignatureMask(original);
    if (psOutputMask != 0u) {
        const auto pixel = diagnostic_pso_detail::GetOrCompileDiagnosticPlaceholderPs(psOutputMask);
        if (!pixel) {
            return E_OUTOFMEMORY;
        }
        if (FAILED(pixel->result)) {
            return pixel->result;
        }
        replacement.PS = {pixel->bytes.data(), pixel->size};
    }

    return device->CreateGraphicsPipelineState(&replacement, iid, out);
}

} // namespace pc_compat
