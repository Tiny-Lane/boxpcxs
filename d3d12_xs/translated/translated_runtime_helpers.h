#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "../../common/win32_module_pinning.h"

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <bit>
#include <cstdint>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pc_compat::translated_detail {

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
        proc.status = pc_compat::LoadPinnedSystem32Module(kSuffix, std::size(kSuffix), mod);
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
        proc.status = pc_compat::LoadPinnedSystem32Module(kSuffix, std::size(kSuffix), mod);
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

// Built-in helper passes share a small process-local cache. The native
// pipeline library alone owns persistent PSO data. Keep exact inputs so
// neither a hash collision nor different macro boundaries can alias.
[[nodiscard]] inline bool CompileOrLoadCachedDxbc(
    const char* sourceName,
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

    if (!sourceName || !*sourceName) sourceName = "internal.hlsl";
    struct Key {
        std::string name, text, entry, profile;
        UINT flags;
        std::vector<std::pair<std::string, std::optional<std::string>>> macros;
        bool operator==(const Key&) const = default;
    };
    struct Entry { Key key; std::vector<uint8_t> code; };
    static std::mutex mutex;
    static std::vector<Entry> entries;
    Key key;
    try {
        key = {sourceName, std::string(source, sourceLen), entryPoint, target, compileFlags, {}};
        if (defines) for (auto* m = defines; m->Name; ++m)
            key.macros.emplace_back(m->Name, m->Definition ? std::optional<std::string>(m->Definition) : std::nullopt);
        const std::lock_guard lock(mutex);
        for (const auto& item : entries) if (item.key == key) {
            outBytecode = item.code;
            return true;
        }
    } catch (...) {
        return false;
    }

    // D3DCompile may run concurrently for independent passes.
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

    try {
        const std::lock_guard lock(mutex);
        if (entries.size() < 64u) {
            for (const auto& item : entries) if (item.key == key) return true;
            entries.push_back({std::move(key), outBytecode});
        }
    } catch (...) {
        // The caller already owns a complete, successful compilation.
    }
    return !outBytecode.empty();
}

} // namespace pc_compat::translated_detail
