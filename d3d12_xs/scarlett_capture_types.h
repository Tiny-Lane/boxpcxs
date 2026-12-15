#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <climits>
#include <cstdint>

namespace pc_compat {

// The 3D ordinal selects a capture. A recording that spans an intervening
// UI PresentX cannot share the selected capture's PresentX interval.
struct ScarlettCaptureFrame {
    UINT scene = 0u;
    UINT64 present = 0ull;

    bool operator==(const ScarlettCaptureFrame&) const = default;
};

struct ScarlettGbufferCaptureDsvView {
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT mipSlice = 0u;
    UINT firstArraySlice = 0u;
    UINT arraySize = 1u;
    D3D12_DSV_FLAGS flags = D3D12_DSV_FLAG_NONE;
    SIZE_T handle = 0u;

    bool operator==(const ScarlettGbufferCaptureDsvView&) const = default;
};

namespace present_capture_detail {

struct SelectedPresentReadback {
    UINT64 present = 0ull;
    // Same-process diagnostic identity of the native queue that records the copy. Never dereferenced.
    uintptr_t queue = 0u;
    UINT64 sceneToken = 0ull;
};

} // namespace present_capture_detail

// A readback lives in its presenter copy slot and is consumed only after the
// slot's fence retires. Keep the state inline without exposing capture code.
struct ScarlettPresentCapture {
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT64 bytes = 0;
    UINT frame = 0;
    UINT plane = 0;
    const wchar_t* outputDir = nullptr; // Process-lifetime capture configuration.
    present_capture_detail::SelectedPresentReadback selected{};
    // The route is recorded with the copy. It is not queried after retirement.
    UINT presenterOutputColorSpace = UINT_MAX;
    bool presenterHdrRoute = false;
    bool pending = false;

    static const wchar_t* Directory() noexcept
    {
        static const wchar_t* const directory = ReadDirectory();
        return directory;
    }
    static UINT MaxOutputWidth() noexcept;
    static bool IsSupportedFormat(DXGI_FORMAT fmt) noexcept;

    bool Record(ID3D12Device* device, ID3D12GraphicsCommandList& list,
                ID3D12Resource* source, D3D12_RESOURCE_STATES state,
                UINT frameIndex, UINT planeIndex, DXGI_FORMAT viewFormat,
                const wchar_t* selectedDir = nullptr,
                present_capture_detail::SelectedPresentReadback identity = {},
                UINT outputColorSpace = UINT_MAX, bool hdrRoute = false) noexcept;
    void Consume() noexcept
    {
        if (pending && buffer) WriteReadback();
    }

private:
    static const wchar_t* ReadDirectory() noexcept;
    void WriteReadback() noexcept;
};

} // namespace pc_compat
