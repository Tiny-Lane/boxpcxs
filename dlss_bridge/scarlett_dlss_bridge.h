#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace pc_compat::dlss {

enum class DlssQualityMode : uint32_t {
    Performance = 0,
    Balanced = 1,
    Quality = 2,
    UltraQuality = 3,
    Dlaa = 4,
    UltraPerformance = 5
};

constexpr uint32_t DlssQualityModeBit(DlssQualityMode mode) {
    return 1u << static_cast<uint32_t>(mode);
}

const char* DlssQualityModeToString(DlssQualityMode mode);

struct DlssAvailabilityInfo {
    bool available = false;
    bool isNvidiaAdapter = false;
    bool ngxCoreLoaded = false;
    bool dlssDllFound = false;
    bool driverUpdateRequired = false;
    uint32_t adapterVendorId = 0;
    uint32_t adapterDeviceId = 0;
    uint32_t minDriverMajor = 0;
    uint32_t minDriverMinor = 0;
    uint32_t supportedModesMask = 0;
    uint32_t lastNgxResult = 0;
    std::string adapterName;
    std::string status;
    std::wstring ngxCorePath;
    std::wstring dlssDllPath;

    bool SupportsMode(DlssQualityMode mode) const {
        return (supportedModesMask & DlssQualityModeBit(mode)) != 0u;
    }
};

struct DlssOptimalResolution {
    uint32_t optimalWidth = 0;
    uint32_t optimalHeight = 0;
    uint32_t minWidth = 0;
    uint32_t minHeight = 0;
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
    float recommendedSharpness = 0.0f;
    bool fromNgxRuntime = false;
};

struct DlssEvalParams {
    ID3D12Resource* colorInput = nullptr;
    ID3D12Resource* depthInput = nullptr;
    ID3D12Resource* motionVectors = nullptr;
    ID3D12Resource* outputTexture = nullptr;
    ID3D12Resource* exposureTexture = nullptr;
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;
    uint32_t colorSubrectX = 0;
    uint32_t colorSubrectY = 0;
    uint32_t depthSubrectX = 0;
    uint32_t depthSubrectY = 0;
    uint32_t mvSubrectX = 0;
    uint32_t mvSubrectY = 0;
    uint32_t outputSubrectX = 0;
    uint32_t outputSubrectY = 0;
    float jitterOffsetX = 0.0f;
    float jitterOffsetY = 0.0f;
    float mvScaleX = 1.0f;
    float mvScaleY = 1.0f;
    float sharpness = 0.0f;
    float preExposure = 1.0f;
    float exposureScale = 1.0f;
    float frameTimeDeltaMs = 16.6667f;
    bool reset = false;
    bool isHdr = true;
    bool depthInverted = true;
    bool mvLowRes = true;
    bool mvJittered = false;
    bool autoExposure = false;
};

struct DlssTelemetry {
    bool available = false;
    bool initialized = false;
    bool active = false;
    uint64_t evalCount = 0;
    uint32_t lastStatus = 0;
    DlssQualityMode qualityMode = DlssQualityMode::Quality;
    uint32_t renderW = 0;
    uint32_t renderH = 0;
    uint32_t outputW = 0;
    uint32_t outputH = 0;
    std::string lastStatusText;
};

// Dynamic NVIDIA DLSS (NGX D3D12) bridge with zero static imports on d3d12.dll,
// dxgi.dll, or nvngx_dlss.dll. Safe to probe and construct on non-NVIDIA GPUs
// or systems without DLSS runtime DLLs installed.
class ScarlettDlssBridge final {
public:
    ScarlettDlssBridge();
    ~ScarlettDlssBridge();

    ScarlettDlssBridge(const ScarlettDlssBridge&) = delete;
    ScarlettDlssBridge& operator=(const ScarlettDlssBridge&) = delete;
    ScarlettDlssBridge(ScarlettDlssBridge&&) = delete;
    ScarlettDlssBridge& operator=(ScarlettDlssBridge&&) = delete;

    // Optional caller-provided directory searched before default locations
    // (exe dir, bin/, third_party/dlss/, NVIDIA NGXCore driver store).
    void SetExtraSearchDirectory(const wchar_t* dirPath);

    // Detects NVIDIA adapter, NGXCore (_nvngx.dll), nvngx_dlss.dll, and
    // SuperSampling capability + supported quality modes without crashing.
    DlssAvailabilityInfo ProbeAvailability(ID3D12Device* nativeDevice);

    // Initializes NGX D3D12 context and parameter blocks for the given device
    // and target/max render dimensions. Feature creation happens lazily on the
    // first Evaluate() call (when an open command list is available).
    bool Init(
        ID3D12Device* nativeDevice,
        uint32_t maxRenderW,
        uint32_t maxRenderH,
        uint32_t outputW,
        uint32_t outputH);

    // Releases active NGX SuperSampling feature, parameters, and device session.
    void Shutdown();

    // Updates active quality preset (recreates NGX feature on next Evaluate).
    bool SetQualityMode(DlssQualityMode mode);
    DlssQualityMode GetQualityMode() const;

    // Queries optimal render dimensions via NGX DLSSOptimalSettingsCallback when
    // available, falling back to standard NVIDIA DLSS scale ratios otherwise.
    bool GetOptimalRenderResolution(
        uint32_t outputW,
        uint32_t outputH,
        DlssQualityMode mode,
        DlssOptimalResolution& outResolution) const;

    // Records DLSS SuperSampling evaluation into cmdList. Creates or recreates
    // the NGX feature handle when dimensions, quality mode, or flags change.
    bool Evaluate(ID3D12GraphicsCommandList* cmdList, const DlssEvalParams& params);

    DlssTelemetry GetTelemetry() const;

private:
    struct Impl;
    mutable std::mutex mutex_;
    std::unique_ptr<Impl> impl_;
};

} // namespace pc_compat::dlss
