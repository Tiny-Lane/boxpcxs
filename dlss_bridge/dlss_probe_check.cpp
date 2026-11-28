#include "scarlett_dlss_bridge.h"

#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cstdio>
#include <string>

namespace {

using PfnD3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using PfnCreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);

std::string WideToAsciiBrief(const std::wstring& s) {
    std::string out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        out.push_back((ch >= 0x20 && ch <= 0x7E) ? static_cast<char>(ch) : '?');
    }
    return out;
}

void PrintProbe(const char* label, const pc_compat::dlss::DlssAvailabilityInfo& info) {
    std::printf(
        "[%s] available=%d nvidia=%d ngxCore=%d dlssDll=%d vendor=0x%04X device=0x%04X modes=0x%X status=\"%s\"\n",
        label,
        info.available ? 1 : 0,
        info.isNvidiaAdapter ? 1 : 0,
        info.ngxCoreLoaded ? 1 : 0,
        info.dlssDllFound ? 1 : 0,
        info.adapterVendorId,
        info.adapterDeviceId,
        info.supportedModesMask,
        info.status.c_str());
    if (!info.ngxCorePath.empty()) {
        std::printf("  ngxCorePath=%s\n", WideToAsciiBrief(info.ngxCorePath).c_str());
    }
    if (!info.dlssDllPath.empty()) {
        std::printf("  dlssDllPath=%s\n", WideToAsciiBrief(info.dlssDllPath).c_str());
    }
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    using namespace pc_compat::dlss;
    ScarlettDlssBridge bridge;

    const DlssAvailabilityInfo nullProbe = bridge.ProbeAvailability(nullptr);
    PrintProbe("null-device", nullProbe);
    if (nullProbe.available) {
        std::printf("FAIL: null device reported available\n");
        return 1;
    }

    DlssOptimalResolution fallbackOpt = {};
    if (!bridge.GetOptimalRenderResolution(1920, 1080, DlssQualityMode::Quality, fallbackOpt) ||
        fallbackOpt.optimalWidth == 0 || fallbackOpt.optimalHeight == 0) {
        std::printf("FAIL: GetOptimalRenderResolution fallback failed\n");
        return 1;
    }
    std::printf(
        "[fallback-opt] 1920x1080 Quality -> %ux%u (fromNgx=%d)\n",
        fallbackOpt.optimalWidth,
        fallbackOpt.optimalHeight,
        fallbackOpt.fromNgxRuntime ? 1 : 0);

    HMODULE d3d12Mod = LoadLibraryW(L"d3d12.dll");
    HMODULE dxgiMod = LoadLibraryW(L"dxgi.dll");
    if (d3d12Mod == nullptr || dxgiMod == nullptr) {
        std::printf("INFO: d3d12.dll/dxgi.dll unavailable on this host; skipping live GPU probe\n");
        return 0;
    }

    const auto createDevice = reinterpret_cast<PfnD3D12CreateDevice>(GetProcAddress(d3d12Mod, "D3D12CreateDevice"));
    const auto createFactory = reinterpret_cast<PfnCreateDXGIFactory1>(GetProcAddress(dxgiMod, "CreateDXGIFactory1"));
    if (createDevice == nullptr || createFactory == nullptr) {
        std::printf("FAIL: failed to resolve D3D12CreateDevice/CreateDXGIFactory1\n");
        return 1;
    }

    Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
    if (SUCCEEDED(createFactory(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(factory.GetAddressOf()))) && factory) {
        Microsoft::WRL::ComPtr<IDXGIAdapter> warpAdapter;
        if (SUCCEEDED(factory->EnumWarpAdapter(__uuidof(IDXGIAdapter), reinterpret_cast<void**>(warpAdapter.GetAddressOf()))) &&
            warpAdapter) {
            Microsoft::WRL::ComPtr<ID3D12Device> warpDevice;
            if (SUCCEEDED(createDevice(
                    warpAdapter.Get(),
                    D3D_FEATURE_LEVEL_11_0,
                    __uuidof(ID3D12Device),
                    reinterpret_cast<void**>(warpDevice.GetAddressOf()))) &&
                warpDevice) {
                const DlssAvailabilityInfo warpProbe = bridge.ProbeAvailability(warpDevice.Get());
                PrintProbe("warp-device", warpProbe);
                if (warpProbe.available) {
                    std::printf("FAIL: WARP software adapter reported DLSS available\n");
                    return 1;
                }
            }
        }
    }

    Microsoft::WRL::ComPtr<ID3D12Device> hwDevice;
    if (SUCCEEDED(createDevice(
            nullptr,
            D3D_FEATURE_LEVEL_12_0,
            __uuidof(ID3D12Device),
            reinterpret_cast<void**>(hwDevice.GetAddressOf()))) &&
        hwDevice) {
        const DlssAvailabilityInfo hwProbe = bridge.ProbeAvailability(hwDevice.Get());
        PrintProbe("hw-device", hwProbe);
        if (hwProbe.available) {
            if (!bridge.Init(hwDevice.Get(), 1280, 720, 1920, 1080)) {
                std::printf("FAIL: Init failed despite ProbeAvailability available=1: %s\n",
                    bridge.GetTelemetry().lastStatusText.c_str());
                return 1;
            }
            DlssOptimalResolution liveOpt = {};
            bridge.GetOptimalRenderResolution(1920, 1080, DlssQualityMode::Quality, liveOpt);
            std::printf(
                "[ngx-opt] 1920x1080 Quality -> %ux%u (min=%ux%u max=%ux%u fromNgx=%d)\n",
                liveOpt.optimalWidth,
                liveOpt.optimalHeight,
                liveOpt.minWidth,
                liveOpt.minHeight,
                liveOpt.maxWidth,
                liveOpt.maxHeight,
                liveOpt.fromNgxRuntime ? 1 : 0);
            bridge.SetQualityMode(DlssQualityMode::Balanced);
            const DlssTelemetry tel = bridge.GetTelemetry();
            std::printf(
                "[telemetry] avail=%d init=%d active=%d evals=%llu mode=%s status=\"%s\"\n",
                tel.available ? 1 : 0,
                tel.initialized ? 1 : 0,
                tel.active ? 1 : 0,
                static_cast<unsigned long long>(tel.evalCount),
                DlssQualityModeToString(tel.qualityMode),
                tel.lastStatusText.c_str());
            bridge.Shutdown();
        }
    } else {
        std::printf("INFO: No hardware D3D12 FL12_0 device created; skipping HW probe\n");
    }

    std::printf("PASS: dlss_probe_check completed cleanly\n");
    return 0;
}
