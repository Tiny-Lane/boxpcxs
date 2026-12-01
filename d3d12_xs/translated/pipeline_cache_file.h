#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <dxgi1_4.h>
#include <wrl/client.h>

namespace pc_compat::translated_shader_cache {

// Both the runtime and standalone precompiler must use the same on-disk
// contract. Version 4 replaces guest-derived keys with host-code identities.
// Old blobs are not loaded or migrated: they cannot prove the new identity.
inline constexpr uint32_t kPipelineCacheMagic = 0x4c504350u; // PCPL
inline constexpr uint32_t kPipelineCacheVersion = 4u;

struct PipelineCacheHeader {
    uint32_t magic = kPipelineCacheMagic;
    uint32_t version = kPipelineCacheVersion;
    uint32_t adapterLow = 0u;
    int32_t adapterHigh = 0;
    uint64_t driverVersion = 0u;
    uint64_t payloadBytes = 0u;
    uint64_t checksum = 0u;
    uint32_t flags = 0u;
    std::array<uint32_t, 5> reserved{};
};
static_assert(sizeof(PipelineCacheHeader) == 64);
static_assert(offsetof(PipelineCacheHeader, checksum) == 32);

inline uint64_t PipelineCacheChecksum(const std::byte* data, size_t size) noexcept
{
    uint64_t value = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) {
        value ^= std::to_integer<uint8_t>(data[i]);
        value *= 1099511628211ull;
    }
    return value;
}

struct PipelineAdapterIdentity {
    uint32_t vendorId = 0;
    uint64_t driverVersion = 0;
};

// Match Victory's IDXGIAdapter::CheckInterfaceSupport(IDXGIDevice) query.
// A zero driver version means the query was unavailable; the native D3D12
// library still performs its own driver compatibility validation.
inline PipelineAdapterIdentity QueryPipelineAdapterIdentity(const LUID& luid) noexcept
{
    using Microsoft::WRL::ComPtr;
    using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
    PipelineAdapterIdentity identity{};
    HMODULE module = GetModuleHandleW(L"dxgi.dll");
    const bool loadedHere = module == nullptr;
    if (loadedHere) module = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) return identity;
    {
        auto create = reinterpret_cast<CreateFactoryFn>(GetProcAddress(module, "CreateDXGIFactory1"));
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter1> adapter;
        if (create && SUCCEEDED(create(IID_PPV_ARGS(factory.GetAddressOf()))) && factory &&
            SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(adapter.GetAddressOf()))) && adapter) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc))) identity.vendorId = desc.VendorId;
            LARGE_INTEGER version{};
            if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &version))) {
                identity.driverVersion = static_cast<uint64_t>(version.QuadPart);
            }
        }
    }
    if (loadedHere) FreeLibrary(module);
    return identity;
}

inline bool ValidatePipelineCache(const PipelineCacheHeader& saved,
    const PipelineCacheHeader& expected, const std::byte* payload, size_t bytes) noexcept
{
    return bytes != 0u && saved.magic == kPipelineCacheMagic &&
        saved.version == kPipelineCacheVersion && saved.adapterLow == expected.adapterLow &&
        saved.adapterHigh == expected.adapterHigh && saved.driverVersion == expected.driverVersion &&
        saved.flags == expected.flags && saved.payloadBytes == bytes &&
        saved.checksum == PipelineCacheChecksum(payload, bytes);
}

} // namespace pc_compat::translated_shader_cache
