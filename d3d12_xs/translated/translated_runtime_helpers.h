#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <bit>
#include <cstdint>
#include <cstring>
#include <iterator>

namespace pc_compat::translated_detail {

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

inline void EmitUavBarrier(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource* res = nullptr) noexcept
{
    const D3D12_RESOURCE_BARRIER b = MakeUavBarrier(res);
    cmdList->ResourceBarrier(1u, &b);
}

} // namespace pc_compat::translated_detail
