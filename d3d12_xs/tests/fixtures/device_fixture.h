#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "xmem_module_fixture.h"

#include <bit>
#include <cstdint>
#include <cwchar>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pc_compat::test_fixtures {

class ScopedHandle final {
public:
    ScopedHandle() noexcept = default;
    explicit ScopedHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~ScopedHandle() noexcept { Reset(); }

    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    ScopedHandle(ScopedHandle&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}
    ScopedHandle& operator=(ScopedHandle&& other) noexcept
    {
        if (this != &other) {
            Reset();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }

    void Reset(HANDLE next = nullptr) noexcept
    {
        if (handle_ && handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
        }
        handle_ = next;
    }

    [[nodiscard]] HANDLE Get() const noexcept { return handle_; }
    [[nodiscard]] explicit operator bool() const noexcept
    {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }

private:
    HANDLE handle_ = nullptr;
};

// Loads d3d12.dll from System32 and creates a native D3D12 device without static d3d12.lib linkage.
inline HRESULT CreateNativeD3D12Device(
    Microsoft::WRL::ComPtr<ID3D12Device>& outDevice,
    HMODULE* outModule = nullptr,
    D3D_FEATURE_LEVEL minFeatureLevel = D3D_FEATURE_LEVEL_11_0) noexcept
{
    outDevice.Reset();
    HMODULE mod = ::LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) {
        return HRESULT_FROM_WIN32(::GetLastError());
    }
    const auto createFn = std::bit_cast<decltype(&D3D12CreateDevice)>(
        ::GetProcAddress(mod, "D3D12CreateDevice"));
    if (!createFn) {
        ::FreeLibrary(mod);
        return E_NOINTERFACE;
    }
    const HRESULT hr = createFn(nullptr, minFeatureLevel, IID_PPV_ARGS(outDevice.GetAddressOf()));
    if (FAILED(hr) || !outDevice) {
        outDevice.Reset();
        ::FreeLibrary(mod);
        return FAILED(hr) ? hr : E_FAIL;
    }
    if (outModule) {
        *outModule = mod;
    }
    return S_OK;
}

class NativeDeviceFixture final {
public:
    NativeDeviceFixture() noexcept = default;
    ~NativeDeviceFixture() noexcept { Reset(); }

    NativeDeviceFixture(const NativeDeviceFixture&) = delete;
    NativeDeviceFixture& operator=(const NativeDeviceFixture&) = delete;

    HRESULT Initialize(
        D3D_FEATURE_LEVEL minFeatureLevel = D3D_FEATURE_LEVEL_11_0,
        bool keepDllPinned = false) noexcept
    {
        if (device_ || borrowed_) {
            return S_OK;
        }
        keepDllPinned_ = keepDllPinned;
        HMODULE loaded = nullptr;
        const HRESULT hr = CreateNativeD3D12Device(device_, &loaded, minFeatureLevel);
        if (FAILED(hr)) {
            return hr;
        }
        d3d12Dll_ = loaded;
        return S_OK;
    }

    // Borrows an externally owned device without taking a reference; Reset never releases it.
    // When existingDevice is null, delegates to Initialize so the fixture creates and owns a device.
    // The caller must keep a borrowed device alive for the fixture lifetime.
    HRESULT InitializeFromExisting(
        ID3D12Device* existingDevice,
        D3D_FEATURE_LEVEL minFeatureLevel = D3D_FEATURE_LEVEL_11_0) noexcept
    {
        if (device_ || borrowed_) {
            return S_OK;
        }
        if (existingDevice != nullptr) {
            borrowed_ = existingDevice;
            return S_OK;
        }
        return Initialize(minFeatureLevel, /*keepDllPinned=*/false);
    }

    void Reset() noexcept
    {
        borrowed_ = nullptr;
        device_.Reset();
        if (d3d12Dll_ && !keepDllPinned_) {
            ::FreeLibrary(d3d12Dll_);
            d3d12Dll_ = nullptr;
        }
    }

    [[nodiscard]] ID3D12Device* Device() const noexcept
    {
        return borrowed_ ? borrowed_ : device_.Get();
    }

    [[nodiscard]] explicit operator bool() const noexcept
    {
        return borrowed_ != nullptr || device_ != nullptr;
    }

private:
    HMODULE d3d12Dll_ = nullptr;
    ID3D12Device* borrowed_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    bool keepDllPinned_ = false;
};

// Discovers and loads xmem.dll using either an explicit path or standard workspace/build search order.
// Callers should keep xmem.dll loaded until process exit so cached mapped-identity proc pointers stay valid.
inline HMODULE TryLoadXMemModule(const std::wstring& explicitPath = {})
{
    if (!explicitPath.empty()) {
        return ::LoadLibraryW(explicitPath.c_str());
    }
    HMODULE gateModule = nullptr;
    if (TryLoadGateXMemModule(gateModule)) return gateModule;
    if (HMODULE existing = ::GetModuleHandleW(L"xmem.dll")) {
        return existing;
    }
    std::vector<std::wstring> candidates;
    candidates.reserve(12u);
    wchar_t exeBuf[MAX_PATH]{};
    const DWORD exeLen = ::GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    if (exeLen > 0u && exeLen < MAX_PATH) {
        std::wstring exeDir(exeBuf, exeLen);
        const size_t slash = exeDir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            exeDir.resize(slash + 1u);
            candidates.push_back(exeDir + L"xmem.dll");
            candidates.push_back(exeDir + L"..\\bin\\xmem.dll");
            candidates.push_back(exeDir + L"..\\..\\bin\\xmem.dll");
            candidates.push_back(exeDir + L"..\\..\\xmem\\build_ninja\\xmem.dll");
            candidates.push_back(exeDir + L"..\\..\\xmem\\build\\xmem.dll");
            candidates.push_back(exeDir + L"..\\..\\..\\xmem\\build_ninja\\xmem.dll");
            candidates.push_back(exeDir + L"..\\..\\..\\xmem\\build\\xmem.dll");
        }
    }
    candidates.push_back(L"..\\..\\xmem\\build_ninja\\xmem.dll");
    candidates.push_back(L"..\\..\\xmem\\build\\xmem.dll");
    candidates.push_back(L"xmem.dll");
    candidates.push_back(L"..\\bin\\xmem.dll");
    candidates.push_back(L"..\\..\\bin\\xmem.dll");
    candidates.push_back(L"boxpcxs\\bin\\xmem.dll");
    candidates.push_back(L"boxpcxs\\xmem\\build_ninja\\xmem.dll");
    candidates.push_back(L"boxpcxs\\xmem\\build\\xmem.dll");
    for (const auto& candidate : candidates) {
        if (HMODULE mod = ::LoadLibraryW(candidate.c_str())) {
            return mod;
        }
    }
    return nullptr;
}

// Acquires the system WARP adapter dynamically from System32\dxgi.dll without static dxgi.lib linkage.
inline bool AcquireSystemWarpAdapter(Microsoft::WRL::ComPtr<IDXGIAdapter1>& outWarp) noexcept
{
    outWarp.Reset();
    wchar_t path[MAX_PATH]{};
    const UINT len = ::GetSystemDirectoryW(path, ARRAYSIZE(path));
    constexpr wchar_t suffix[] = L"\\dxgi.dll";
    if (len == 0u || len > ARRAYSIZE(path) - ARRAYSIZE(suffix)) {
        return false;
    }
    std::wmemcpy(path + len, suffix, ARRAYSIZE(suffix));
    HMODULE dxgi = ::LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dxgi) {
        return false;
    }
    using CreateDxgiFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
    const auto createFactory1 = std::bit_cast<CreateDxgiFactory1Fn>(
        ::GetProcAddress(dxgi, "CreateDXGIFactory1"));
    bool ok = false;
    if (createFactory1) {
        Microsoft::WRL::ComPtr<IDXGIFactory4> factory4;
        if (SUCCEEDED(createFactory1(__uuidof(IDXGIFactory4),
                                     reinterpret_cast<void**>(factory4.GetAddressOf()))) &&
            factory4) {
            ok = SUCCEEDED(factory4->EnumWarpAdapter(
                     __uuidof(IDXGIAdapter1),
                     reinterpret_cast<void**>(outWarp.GetAddressOf()))) &&
                 (outWarp != nullptr);
        }
    }
    ::FreeLibrary(dxgi);
    return ok;
}

// Creates a D3D12 device on the given adapter via System32\d3d12.dll without static d3d12.lib linkage.
// The loaded module handle is released after the call; the created device keeps the module alive.
inline HRESULT CreateD3D12DeviceOnAdapter(
    IUnknown* adapter,
    Microsoft::WRL::ComPtr<ID3D12Device>& outDevice,
    D3D_FEATURE_LEVEL minFeatureLevel = D3D_FEATURE_LEVEL_11_0) noexcept
{
    outDevice.Reset();
    HMODULE mod = ::LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) {
        return HRESULT_FROM_WIN32(::GetLastError());
    }
    const auto createFn = std::bit_cast<decltype(&D3D12CreateDevice)>(
        ::GetProcAddress(mod, "D3D12CreateDevice"));
    if (!createFn) {
        ::FreeLibrary(mod);
        return E_NOINTERFACE;
    }
    const HRESULT hr = createFn(adapter, minFeatureLevel, IID_PPV_ARGS(outDevice.GetAddressOf()));
    if (FAILED(hr) || !outDevice) {
        ::FreeLibrary(mod);
        outDevice.Reset();
        return FAILED(hr) ? hr : E_FAIL;
    }
    // Keep the module loaded for the lifetime of the created device. Releasing
    // the handle here can unload d3d12.dll while the device vtable is live.
    return S_OK;
}

// Creates a D3D12 device on the system WARP adapter, reusing AcquireSystemWarpAdapter.
inline bool CreateWarpD3D12Device(
    Microsoft::WRL::ComPtr<ID3D12Device>& outDevice,
    D3D_FEATURE_LEVEL minFeatureLevel = D3D_FEATURE_LEVEL_11_0) noexcept
{
    outDevice.Reset();
    Microsoft::WRL::ComPtr<IDXGIAdapter1> warp;
    if (!AcquireSystemWarpAdapter(warp)) {
        return false;
    }
    // AcquireSystemWarpAdapter releases its dxgi module handle before returning.
    // Re-pin the module for the adapter lifetime during device creation; the
    // handle is intentionally leaked for this process-lifetime test helper.
    (void)::LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return SUCCEEDED(CreateD3D12DeviceOnAdapter(warp.Get(), outDevice, minFeatureLevel)) &&
           outDevice != nullptr;
}

// Compiles HLSL via System32\d3dcompiler_47.dll into owned DXBC bytecode without static d3dcompiler.lib linkage.
inline bool CompileHlslShaderDxbc(
    std::string_view source,
    const char* entryPoint,
    const char* target,
    UINT flags1,
    std::vector<uint8_t>& outBytecode)
{
    outBytecode.clear();
    HMODULE compiler = ::LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!compiler) {
        return false;
    }
    const auto compileFn = std::bit_cast<decltype(&D3DCompile)>(
        ::GetProcAddress(compiler, "D3DCompile"));
    bool ok = false;
    if (compileFn) {
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        if (SUCCEEDED(compileFn(source.data(), source.size(), nullptr, nullptr, nullptr,
                                entryPoint, target, flags1, 0u, blob.GetAddressOf(), nullptr)) &&
            blob) {
            const auto* begin = static_cast<const uint8_t*>(blob->GetBufferPointer());
            outBytecode.assign(begin, begin + blob->GetBufferSize());
            ok = !outBytecode.empty();
        }
    }
    ::FreeLibrary(compiler);
    return ok;
}

} // namespace pc_compat::test_fixtures
