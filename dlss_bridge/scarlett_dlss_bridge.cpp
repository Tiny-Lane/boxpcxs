#include "scarlett_dlss_bridge.h"
#include "ngx_runtime_loader.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace pc_compat::dlss {
namespace {

constexpr unsigned long long kScarlettNgxAppId = 0x534341524C455454ull;
constexpr const char* kScarlettNgxProjectId = "f4a92c1e-7b6d-4e3a-9c51-2d8f0b1a6e93";
constexpr const char* kScarlettNgxEngineVersion = "1.0";

NVSDK_NGX_PerfQuality_Value MapQualityModeToNgx(DlssQualityMode mode) {
    switch (mode) {
        case DlssQualityMode::Performance: return NVSDK_NGX_PerfQuality_Value_MaxPerf;
        case DlssQualityMode::Balanced: return NVSDK_NGX_PerfQuality_Value_Balanced;
        case DlssQualityMode::Quality: return NVSDK_NGX_PerfQuality_Value_MaxQuality;
        case DlssQualityMode::UltraQuality: return NVSDK_NGX_PerfQuality_Value_UltraQuality;
        case DlssQualityMode::Dlaa: return NVSDK_NGX_PerfQuality_Value_DLAA;
        case DlssQualityMode::UltraPerformance: return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
        default: return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    }
}

uint32_t AlignEvenClamped(uint32_t value, uint32_t minVal, uint32_t maxVal) {
    uint32_t v = std::clamp(value, minVal, maxVal);
    v = (v + 1u) & ~1u;
    if (v > maxVal) {
        v = maxVal & ~1u;
    }
    return std::max(v, minVal);
}

void ComputeFallbackOptimalResolution(
    uint32_t outputW,
    uint32_t outputH,
    DlssQualityMode mode,
    DlssOptimalResolution& outRes) {
    float scale = 0.6666667f;
    switch (mode) {
        case DlssQualityMode::UltraPerformance: scale = 0.33333334f; break;
        case DlssQualityMode::Performance: scale = 0.50f; break;
        case DlssQualityMode::Balanced: scale = 0.58f; break;
        case DlssQualityMode::Quality: scale = 0.6666667f; break;
        case DlssQualityMode::UltraQuality: scale = 0.77f; break;
        case DlssQualityMode::Dlaa: scale = 1.0f; break;
        default: scale = 0.6666667f; break;
    }
    const uint32_t minBoundW = std::min<uint32_t>(32u, outputW);
    const uint32_t minBoundH = std::min<uint32_t>(32u, outputH);
    const uint32_t optW = AlignEvenClamped(static_cast<uint32_t>(std::lround(outputW * scale)), minBoundW, outputW);
    const uint32_t optH = AlignEvenClamped(static_cast<uint32_t>(std::lround(outputH * scale)), minBoundH, outputH);

    outRes.optimalWidth = optW;
    outRes.optimalHeight = optH;
    outRes.minWidth = AlignEvenClamped(static_cast<uint32_t>(std::lround(outputW * 0.5f)), minBoundW, optW);
    outRes.minHeight = AlignEvenClamped(static_cast<uint32_t>(std::lround(outputH * 0.5f)), minBoundH, optH);
    outRes.maxWidth = outputW;
    outRes.maxHeight = outputH;
    outRes.recommendedSharpness = 0.0f;
    outRes.fromNgxRuntime = false;
}

bool QueryNgxOptimalResolution(
    NVSDK_NGX_Parameter* params,
    uint32_t outputW,
    uint32_t outputH,
    DlssQualityMode mode,
    DlssOptimalResolution& outRes) {
    if (params == nullptr || outputW == 0 || outputH == 0) {
        return false;
    }

    void* rawCallback = nullptr;
    const NVSDK_NGX_Result cbLookup =
        params->Get(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &rawCallback);
    if (NVSDK_NGX_FAILED(cbLookup) || rawCallback == nullptr) {
        return false;
    }

    const auto callback = reinterpret_cast<PFN_NVSDK_NGX_DLSS_GetOptimalSettingsCallback>(rawCallback);
    params->Set(NVSDK_NGX_Parameter_Width, static_cast<unsigned int>(outputW));
    params->Set(NVSDK_NGX_Parameter_Height, static_cast<unsigned int>(outputH));
    params->Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(MapQualityModeToNgx(mode)));

    const NVSDK_NGX_Result cbRes = callback(params);
    if (NVSDK_NGX_FAILED(cbRes)) {
        return false;
    }

    unsigned int optW = 0;
    unsigned int optH = 0;
    unsigned int minW = 0;
    unsigned int minH = 0;
    unsigned int maxW = 0;
    unsigned int maxH = 0;
    float sharpness = 0.0f;

    if (NVSDK_NGX_FAILED(params->Get(NVSDK_NGX_Parameter_OutWidth, &optW)) ||
        NVSDK_NGX_FAILED(params->Get(NVSDK_NGX_Parameter_OutHeight, &optH)) ||
        optW == 0 || optH == 0) {
        return false;
    }

    params->Get(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width, &minW);
    params->Get(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height, &minH);
    params->Get(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width, &maxW);
    params->Get(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height, &maxH);
    params->Get(NVSDK_NGX_Parameter_Sharpness, &sharpness);

    outRes.optimalWidth = optW;
    outRes.optimalHeight = optH;
    outRes.minWidth = (minW > 0) ? minW : optW;
    outRes.minHeight = (minH > 0) ? minH : optH;
    outRes.maxWidth = (maxW > 0) ? maxW : outputW;
    outRes.maxHeight = (maxH > 0) ? maxH : outputH;
    outRes.recommendedSharpness = sharpness;
    outRes.fromNgxRuntime = true;
    return true;
}

NVSDK_NGX_Result InitNgxSession(
    const detail::NgxD3D12Api& api,
    ID3D12Device* device,
    const std::vector<std::wstring>& searchDirs,
    const std::wstring& dataPath) {
    std::vector<const wchar_t*> pathPtrs;
    pathPtrs.reserve(searchDirs.size());
    for (const auto& dir : searchDirs) {
        pathPtrs.push_back(dir.c_str());
    }

    NVSDK_NGX_FeatureCommonInfo commonInfo = {};
    commonInfo.PathListInfo.Path = pathPtrs.empty() ? nullptr : pathPtrs.data();
    commonInfo.PathListInfo.Length = static_cast<unsigned int>(pathPtrs.size());
    commonInfo.InternalData = nullptr;
    commonInfo.LoggingInfo.LoggingCallback = nullptr;
    commonInfo.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;
    commonInfo.LoggingInfo.DisableOtherLoggingSinks = true;

    NVSDK_NGX_Result res = NVSDK_NGX_Result_Fail;
    if (api.initProjectId != nullptr) {
        res = api.initProjectId(
            kScarlettNgxProjectId,
            NVSDK_NGX_ENGINE_TYPE_CUSTOM,
            kScarlettNgxEngineVersion,
            dataPath.c_str(),
            device,
            NVSDK_NGX_Version_API,
            &commonInfo);
        if (NVSDK_NGX_SUCCEED(res)) {
            return res;
        }
    }
    if (api.initExt != nullptr) {
        res = api.initExt(
            kScarlettNgxAppId,
            dataPath.c_str(),
            device,
            NVSDK_NGX_Version_API,
            &commonInfo);
    }
    return res;
}

void ShutdownNgxSession(const detail::NgxD3D12Api& api, ID3D12Device* device) {
    if (api.shutdown1 != nullptr && device != nullptr) {
        unsigned int shutdownState = 0u;
        api.shutdown1(device, &shutdownState);
    } else if (api.shutdown != nullptr) {
        api.shutdown();
    }
}

uint32_t ProbeSupportedModes(NVSDK_NGX_Parameter* capParams) {
    constexpr DlssQualityMode kAllModes[] = {
        DlssQualityMode::Performance,
        DlssQualityMode::Balanced,
        DlssQualityMode::Quality,
        DlssQualityMode::UltraQuality,
        DlssQualityMode::Dlaa,
        DlssQualityMode::UltraPerformance
    };
    uint32_t mask = 0u;
    for (DlssQualityMode mode : kAllModes) {
        DlssOptimalResolution opt = {};
        if (QueryNgxOptimalResolution(capParams, 1920u, 1080u, mode, opt)) {
            mask |= DlssQualityModeBit(mode);
        }
    }
    if (mask == 0u) {
        mask = DlssQualityModeBit(DlssQualityMode::Performance) |
            DlssQualityModeBit(DlssQualityMode::Balanced) |
            DlssQualityModeBit(DlssQualityMode::Quality) |
            DlssQualityModeBit(DlssQualityMode::Dlaa) |
            DlssQualityModeBit(DlssQualityMode::UltraPerformance);
    }
    return mask;
}

void PopulateAvailabilityFromCapabilities(
    NVSDK_NGX_Parameter* capParams,
    DlssAvailabilityInfo& info) {
    int needsUpdatedDriver = 0;
    unsigned int minDriverMajor = 0;
    unsigned int minDriverMinor = 0;
    int ssAvailable = 0;
    unsigned int featureInitResult = 0;

    capParams->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsUpdatedDriver);
    capParams->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &minDriverMajor);
    capParams->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &minDriverMinor);
    capParams->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &ssAvailable);
    capParams->Get(NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &featureInitResult);

    info.driverUpdateRequired = (needsUpdatedDriver != 0);
    info.minDriverMajor = minDriverMajor;
    info.minDriverMinor = minDriverMinor;
    if (featureInitResult != 0u) {
        info.lastNgxResult = featureInitResult;
    }

    if (info.driverUpdateRequired) {
        char msg[192] = {};
        std::snprintf(
            msg,
            sizeof(msg),
            "NVIDIA driver update required for DLSS (minimum %u.%u)",
            minDriverMajor,
            minDriverMinor);
        info.available = false;
        info.status = msg;
        return;
    }

    if (ssAvailable == 0) {
        std::string msg = "NVIDIA NGXCore loaded, but DLSS SuperSampling is unavailable";
        if (!info.dlssDllFound) {
            msg += " (nvngx_dlss.dll not found in exe dir, bin/, third_party/dlss/, or NGX OTA)";
        } else if (featureInitResult != 0u) {
            msg += " (FeatureInitResult=" +
                detail::FormatNgxResult(static_cast<NVSDK_NGX_Result>(featureInitResult)) + ")";
        }
        info.available = false;
        info.status = msg;
        return;
    }

    info.available = true;
    info.supportedModesMask = ProbeSupportedModes(capParams);
    info.status = "NVIDIA DLSS available";
    if (!info.adapterName.empty()) {
        info.status += " (" + info.adapterName + ")";
    }
}

int BuildFeatureCreateFlags(const DlssEvalParams& params) {
    int flags = NVSDK_NGX_DLSS_Feature_Flags_None;
    if (params.isHdr) {
        flags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
    }
    if (params.depthInverted) {
        flags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    }
    if (params.mvLowRes) {
        flags |= NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    }
    if (params.mvJittered) {
        flags |= NVSDK_NGX_DLSS_Feature_Flags_MVJittered;
    }
    if (params.autoExposure) {
        flags |= NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
    }
    if (params.sharpness > 0.0f) {
        flags |= NVSDK_NGX_DLSS_Feature_Flags_DoSharpening;
    }
    return flags;
}

} // namespace

const char* DlssQualityModeToString(DlssQualityMode mode) {
    switch (mode) {
        case DlssQualityMode::Performance: return "Performance";
        case DlssQualityMode::Balanced: return "Balanced";
        case DlssQualityMode::Quality: return "Quality";
        case DlssQualityMode::UltraQuality: return "UltraQuality";
        case DlssQualityMode::Dlaa: return "DLAA";
        case DlssQualityMode::UltraPerformance: return "UltraPerformance";
        default: return "Unknown";
    }
}

struct ScarlettDlssBridge::Impl {
    std::wstring extraSearchDir;
    detail::NgxD3D12Api api;
    ID3D12Device* device = nullptr;
    NVSDK_NGX_Parameter* capParams = nullptr;
    NVSDK_NGX_Parameter* evalParams = nullptr;
    NVSDK_NGX_Handle* featureHandle = nullptr;

    bool ngxInitialized = false;
    bool initialized = false;
    bool active = false;
    bool featureDirty = true;
    bool forceNextReset = true;

    DlssQualityMode qualityMode = DlssQualityMode::Quality;
    uint32_t maxRenderW = 0;
    uint32_t maxRenderH = 0;
    uint32_t outputW = 0;
    uint32_t outputH = 0;
    uint32_t lastRenderW = 0;
    uint32_t lastRenderH = 0;
    uint32_t lastOutputW = 0;
    uint32_t lastOutputH = 0;

    uint32_t featureMaxRenderW = 0;
    uint32_t featureMaxRenderH = 0;
    uint32_t featureOutputW = 0;
    uint32_t featureOutputH = 0;
    int featureCreateFlags = 0;
    DlssQualityMode featureQualityMode = DlssQualityMode::Quality;

    uint64_t evalCount = 0;
    NVSDK_NGX_Result lastStatus = NVSDK_NGX_Result_Fail;
    std::string lastStatusText = "Uninitialized";
    DlssAvailabilityInfo lastProbe;

    void ReleaseFeatureLocked() {
        if (featureHandle != nullptr && api.releaseFeature != nullptr) {
            if (evalParams != nullptr) {
                evalParams->Set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);
            }
            api.releaseFeature(featureHandle);
        }
        featureHandle = nullptr;
        active = false;
        featureDirty = true;
        forceNextReset = true;
    }

    void ShutdownLocked() {
        ReleaseFeatureLocked();
        if (evalParams != nullptr && api.destroyParameters != nullptr) {
            api.destroyParameters(evalParams);
        }
        evalParams = nullptr;
        if (capParams != nullptr && api.destroyParameters != nullptr) {
            api.destroyParameters(capParams);
        }
        capParams = nullptr;
        if (ngxInitialized) {
            ShutdownNgxSession(api, device);
            ngxInitialized = false;
        }
        api.Unload();
        device = nullptr;
        initialized = false;
        active = false;
        featureDirty = true;
        forceNextReset = true;
        maxRenderW = 0;
        maxRenderH = 0;
        outputW = 0;
        outputH = 0;
    }
};

ScarlettDlssBridge::ScarlettDlssBridge()
    : impl_(std::make_unique<Impl>()) {}

ScarlettDlssBridge::~ScarlettDlssBridge() {
    Shutdown();
}

void ScarlettDlssBridge::SetExtraSearchDirectory(const wchar_t* dirPath) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (dirPath != nullptr && *dirPath != L'\0') {
        impl_->extraSearchDir = dirPath;
    } else {
        impl_->extraSearchDir.clear();
    }
}

DlssAvailabilityInfo ScarlettDlssBridge::ProbeAvailability(ID3D12Device* nativeDevice) {
    std::lock_guard<std::mutex> lock(mutex_);
    DlssAvailabilityInfo info;

    if (nativeDevice == nullptr) {
        info.status = "Null ID3D12Device";
        impl_->lastProbe = info;
        return info;
    }

    if (impl_->initialized && impl_->device == nativeDevice) {
        return impl_->lastProbe;
    }

    const detail::AdapterProbeResult adapter = detail::QueryDeviceAdapterInfo(nativeDevice);
    info.adapterVendorId = adapter.vendorId;
    info.adapterDeviceId = adapter.deviceId;
    info.adapterName = adapter.adapterName;
    info.isNvidiaAdapter = adapter.isNvidia;

    if (adapter.queried && adapter.isSoftware) {
        info.status = "Software adapter does not support NVIDIA DLSS (" + adapter.adapterName + ")";
        impl_->lastProbe = info;
        return info;
    }
    if (adapter.queried && !adapter.isNvidia) {
        char msg[256] = {};
        std::snprintf(
            msg,
            sizeof(msg),
            "Non-NVIDIA GPU adapter (%s, vendor=0x%04X)",
            adapter.adapterName.c_str(),
            adapter.vendorId);
        info.status = msg;
        impl_->lastProbe = info;
        return info;
    }

    const std::vector<std::wstring> searchDirs = detail::BuildDlssSearchDirectories(impl_->extraSearchDir);
    info.dlssDllPath = detail::FindDlssSnippetDll(searchDirs);
    info.dlssDllFound = !info.dlssDllPath.empty();

    detail::NgxD3D12Api probeApi;
    std::string loadError;
    if (!detail::LoadNgxCoreRuntime(searchDirs, probeApi, loadError)) {
        info.status = loadError;
        impl_->lastProbe = info;
        return info;
    }
    info.ngxCoreLoaded = true;
    info.ngxCorePath = probeApi.loadedPath;

    const std::wstring dataPath = detail::ResolveWritableNgxDataPath();
    const NVSDK_NGX_Result initRes = InitNgxSession(probeApi, nativeDevice, searchDirs, dataPath);
    info.lastNgxResult = static_cast<uint32_t>(initRes);
    if (NVSDK_NGX_FAILED(initRes)) {
        info.status = "NVSDK_NGX_D3D12_Init failed: " + detail::FormatNgxResult(initRes);
        probeApi.Unload();
        impl_->lastProbe = info;
        return info;
    }

    NVSDK_NGX_Parameter* capParams = nullptr;
    const NVSDK_NGX_Result capRes = probeApi.getCapabilityParameters(&capParams);
    info.lastNgxResult = static_cast<uint32_t>(capRes);
    if (NVSDK_NGX_FAILED(capRes) || capParams == nullptr) {
        info.status = "NVSDK_NGX_D3D12_GetCapabilityParameters failed: " + detail::FormatNgxResult(capRes);
        ShutdownNgxSession(probeApi, nativeDevice);
        probeApi.Unload();
        impl_->lastProbe = info;
        return info;
    }

    PopulateAvailabilityFromCapabilities(capParams, info);

    probeApi.destroyParameters(capParams);
    ShutdownNgxSession(probeApi, nativeDevice);
    probeApi.Unload();

    impl_->lastProbe = info;
    return info;
}

bool ScarlettDlssBridge::Init(
    ID3D12Device* nativeDevice,
    uint32_t maxRenderW,
    uint32_t maxRenderH,
    uint32_t outputW,
    uint32_t outputH) {
    std::lock_guard<std::mutex> lock(mutex_);
    impl_->ShutdownLocked();

    if (nativeDevice == nullptr || maxRenderW < 16u || maxRenderH < 16u || outputW < 16u || outputH < 16u) {
        impl_->lastStatus = NVSDK_NGX_Result_FAIL_InvalidParameter;
        impl_->lastStatusText = "Invalid Init arguments (null device or dimensions < 16)";
        return false;
    }

    DlssAvailabilityInfo info;
    const detail::AdapterProbeResult adapter = detail::QueryDeviceAdapterInfo(nativeDevice);
    info.adapterVendorId = adapter.vendorId;
    info.adapterDeviceId = adapter.deviceId;
    info.adapterName = adapter.adapterName;
    info.isNvidiaAdapter = adapter.isNvidia;

    if (adapter.queried && (adapter.isSoftware || !adapter.isNvidia)) {
        info.status = adapter.isSoftware
            ? ("Software adapter does not support NVIDIA DLSS (" + adapter.adapterName + ")")
            : ("Non-NVIDIA GPU adapter (" + adapter.adapterName + ")");
        impl_->lastProbe = info;
        impl_->lastStatus = NVSDK_NGX_Result_FAIL_FeatureNotSupported;
        impl_->lastStatusText = info.status;
        return false;
    }

    const std::vector<std::wstring> searchDirs = detail::BuildDlssSearchDirectories(impl_->extraSearchDir);
    info.dlssDllPath = detail::FindDlssSnippetDll(searchDirs);
    info.dlssDllFound = !info.dlssDllPath.empty();

    std::string loadError;
    if (!detail::LoadNgxCoreRuntime(searchDirs, impl_->api, loadError)) {
        info.status = loadError;
        impl_->lastProbe = info;
        impl_->lastStatus = NVSDK_NGX_Result_FAIL_PlatformError;
        impl_->lastStatusText = loadError;
        return false;
    }
    info.ngxCoreLoaded = true;
    info.ngxCorePath = impl_->api.loadedPath;

    const std::wstring dataPath = detail::ResolveWritableNgxDataPath();
    const NVSDK_NGX_Result initRes = InitNgxSession(impl_->api, nativeDevice, searchDirs, dataPath);
    info.lastNgxResult = static_cast<uint32_t>(initRes);
    if (NVSDK_NGX_FAILED(initRes)) {
        info.status = "NVSDK_NGX_D3D12_Init failed: " + detail::FormatNgxResult(initRes);
        impl_->lastProbe = info;
        impl_->lastStatus = initRes;
        impl_->lastStatusText = info.status;
        impl_->ShutdownLocked();
        return false;
    }
    impl_->device = nativeDevice;
    impl_->ngxInitialized = true;

    const NVSDK_NGX_Result capRes = impl_->api.getCapabilityParameters(&impl_->capParams);
    info.lastNgxResult = static_cast<uint32_t>(capRes);
    if (NVSDK_NGX_FAILED(capRes) || impl_->capParams == nullptr) {
        info.status = "NVSDK_NGX_D3D12_GetCapabilityParameters failed: " + detail::FormatNgxResult(capRes);
        impl_->lastProbe = info;
        impl_->lastStatus = capRes;
        impl_->lastStatusText = info.status;
        impl_->ShutdownLocked();
        return false;
    }

    PopulateAvailabilityFromCapabilities(impl_->capParams, info);
    impl_->lastProbe = info;
    if (!info.available) {
        impl_->lastStatus = static_cast<NVSDK_NGX_Result>(
            info.lastNgxResult != 0u ? info.lastNgxResult : NVSDK_NGX_Result_FAIL_FeatureNotSupported);
        impl_->lastStatusText = info.status;
        impl_->ShutdownLocked();
        return false;
    }

    const NVSDK_NGX_Result allocRes = impl_->api.allocateParameters(&impl_->evalParams);
    if (NVSDK_NGX_FAILED(allocRes) || impl_->evalParams == nullptr) {
        impl_->lastStatus = allocRes;
        impl_->lastStatusText = "NVSDK_NGX_D3D12_AllocateParameters failed: " + detail::FormatNgxResult(allocRes);
        impl_->ShutdownLocked();
        return false;
    }

    impl_->maxRenderW = maxRenderW;
    impl_->maxRenderH = maxRenderH;
    impl_->outputW = outputW;
    impl_->outputH = outputH;
    impl_->lastRenderW = maxRenderW;
    impl_->lastRenderH = maxRenderH;
    impl_->lastOutputW = outputW;
    impl_->lastOutputH = outputH;
    impl_->initialized = true;
    impl_->featureDirty = true;
    impl_->forceNextReset = true;
    impl_->lastStatus = NVSDK_NGX_Result_Success;
    impl_->lastStatusText = "Initialized";
    return true;
}

void ScarlettDlssBridge::Shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    impl_->ShutdownLocked();
    impl_->lastStatusText = "Shutdown";
}

bool ScarlettDlssBridge::SetQualityMode(DlssQualityMode mode) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (static_cast<uint32_t>(mode) > static_cast<uint32_t>(DlssQualityMode::UltraPerformance)) {
        return false;
    }
    if (impl_->lastProbe.available && !impl_->lastProbe.SupportsMode(mode)) {
        impl_->lastStatus = NVSDK_NGX_Result_FAIL_UnsupportedParameter;
        impl_->lastStatusText = std::string("Unsupported DLSS quality mode: ") + DlssQualityModeToString(mode);
        return false;
    }
    if (impl_->qualityMode != mode) {
        impl_->qualityMode = mode;
        impl_->featureDirty = true;
    }
    return true;
}

DlssQualityMode ScarlettDlssBridge::GetQualityMode() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return impl_->qualityMode;
}

bool ScarlettDlssBridge::GetOptimalRenderResolution(
    uint32_t outputW,
    uint32_t outputH,
    DlssQualityMode mode,
    DlssOptimalResolution& outResolution) const {
    if (outputW < 16u || outputH < 16u) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (impl_->capParams != nullptr &&
        QueryNgxOptimalResolution(impl_->capParams, outputW, outputH, mode, outResolution)) {
        return true;
    }
    ComputeFallbackOptimalResolution(outputW, outputH, mode, outResolution);
    return true;
}

bool ScarlettDlssBridge::Evaluate(ID3D12GraphicsCommandList* cmdList, const DlssEvalParams& params) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!impl_->initialized || impl_->evalParams == nullptr) {
        impl_->lastStatus = NVSDK_NGX_Result_FAIL_NotInitialized;
        impl_->lastStatusText = "DLSS bridge is not initialized";
        return false;
    }
    if (cmdList == nullptr ||
        params.colorInput == nullptr ||
        params.depthInput == nullptr ||
        params.motionVectors == nullptr ||
        params.outputTexture == nullptr) {
        impl_->lastStatus = NVSDK_NGX_Result_FAIL_MissingInput;
        impl_->lastStatusText = "Missing required D3D12 resource or command list for DLSS Evaluate";
        return false;
    }

    const uint32_t renderW = (params.renderWidth > 0u) ? params.renderWidth : impl_->maxRenderW;
    const uint32_t renderH = (params.renderHeight > 0u) ? params.renderHeight : impl_->maxRenderH;
    const uint32_t outW = (params.outputWidth > 0u) ? params.outputWidth : impl_->outputW;
    const uint32_t outH = (params.outputHeight > 0u) ? params.outputHeight : impl_->outputH;
    if (renderW < 16u || renderH < 16u || outW < 16u || outH < 16u) {
        impl_->lastStatus = NVSDK_NGX_Result_FAIL_InvalidParameter;
        impl_->lastStatusText = "Invalid render/output dimensions for DLSS Evaluate";
        return false;
    }

    const int createFlags = BuildFeatureCreateFlags(params);
    const bool needRecreate =
        (impl_->featureHandle == nullptr) ||
        impl_->featureDirty ||
        (impl_->featureQualityMode != impl_->qualityMode) ||
        (impl_->featureOutputW != outW) ||
        (impl_->featureOutputH != outH) ||
        (renderW > impl_->featureMaxRenderW) ||
        (renderH > impl_->featureMaxRenderH) ||
        (impl_->featureCreateFlags != createFlags);

    if (needRecreate) {
        impl_->ReleaseFeatureLocked();

        const uint32_t createRenderW = std::max(impl_->maxRenderW, renderW);
        const uint32_t createRenderH = std::max(impl_->maxRenderH, renderH);
        impl_->evalParams->Reset();
        impl_->evalParams->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
        impl_->evalParams->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
        impl_->evalParams->Set(NVSDK_NGX_Parameter_Width, static_cast<unsigned int>(createRenderW));
        impl_->evalParams->Set(NVSDK_NGX_Parameter_Height, static_cast<unsigned int>(createRenderH));
        impl_->evalParams->Set(NVSDK_NGX_Parameter_OutWidth, static_cast<unsigned int>(outW));
        impl_->evalParams->Set(NVSDK_NGX_Parameter_OutHeight, static_cast<unsigned int>(outH));
        impl_->evalParams->Set(
            NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(MapQualityModeToNgx(impl_->qualityMode)));
        impl_->evalParams->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, createFlags);
        impl_->evalParams->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);

        const NVSDK_NGX_Result createRes = impl_->api.createFeature(
            cmdList,
            NVSDK_NGX_Feature_SuperSampling,
            impl_->evalParams,
            &impl_->featureHandle);
        impl_->lastStatus = createRes;
        if (NVSDK_NGX_FAILED(createRes) || impl_->featureHandle == nullptr) {
            impl_->featureHandle = nullptr;
            impl_->active = false;
            impl_->lastStatusText = "NVSDK_NGX_D3D12_CreateFeature failed: " + detail::FormatNgxResult(createRes);
            return false;
        }

        impl_->maxRenderW = createRenderW;
        impl_->maxRenderH = createRenderH;
        impl_->outputW = outW;
        impl_->outputH = outH;
        impl_->featureMaxRenderW = createRenderW;
        impl_->featureMaxRenderH = createRenderH;
        impl_->featureOutputW = outW;
        impl_->featureOutputH = outH;
        impl_->featureCreateFlags = createFlags;
        impl_->featureQualityMode = impl_->qualityMode;
        impl_->featureDirty = false;
        impl_->forceNextReset = true;
    }

    const bool doReset = params.reset || impl_->forceNextReset;
    const float preExposure = (params.preExposure > 0.0f) ? params.preExposure : 1.0f;
    const float exposureScale = (params.exposureScale > 0.0f) ? params.exposureScale : 1.0f;

    impl_->evalParams->Reset();
    impl_->evalParams->Set(NVSDK_NGX_Parameter_Color, params.colorInput);
    impl_->evalParams->Set(NVSDK_NGX_Parameter_Output, params.outputTexture);
    impl_->evalParams->Set(NVSDK_NGX_Parameter_Depth, params.depthInput);
    impl_->evalParams->Set(NVSDK_NGX_Parameter_MotionVectors, params.motionVectors);
    impl_->evalParams->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, params.jitterOffsetX);
    impl_->evalParams->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, params.jitterOffsetY);
    impl_->evalParams->Set(NVSDK_NGX_Parameter_Reset, doReset ? 1 : 0);
    impl_->evalParams->Set(NVSDK_NGX_Parameter_MV_Scale_X, params.mvScaleX);
    impl_->evalParams->Set(NVSDK_NGX_Parameter_MV_Scale_Y, params.mvScaleY);
    impl_->evalParams->Set(NVSDK_NGX_Parameter_Sharpness, params.sharpness);
    impl_->evalParams->Set(
        NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, static_cast<unsigned int>(renderW));
    impl_->evalParams->Set(
        NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, static_cast<unsigned int>(renderH));
    impl_->evalParams->Set(
        NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, static_cast<unsigned int>(params.colorSubrectX));
    impl_->evalParams->Set(
        NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, static_cast<unsigned int>(params.colorSubrectY));
    impl_->evalParams->Set(
        NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, static_cast<unsigned int>(params.depthSubrectX));
    impl_->evalParams->Set(
        NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, static_cast<unsigned int>(params.depthSubrectY));
    impl_->evalParams->Set(
        NVSDK_NGX_Parameter_DLSS_Input_MV_Subrect_Base_X, static_cast<unsigned int>(params.mvSubrectX));
    impl_->evalParams->Set(
        NVSDK_NGX_Parameter_DLSS_Input_MV_Subrect_Base_Y, static_cast<unsigned int>(params.mvSubrectY));
    impl_->evalParams->Set(
        NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, static_cast<unsigned int>(params.outputSubrectX));
    impl_->evalParams->Set(
        NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, static_cast<unsigned int>(params.outputSubrectY));
    impl_->evalParams->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, preExposure);
    impl_->evalParams->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, exposureScale);
    impl_->evalParams->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, params.frameTimeDeltaMs);
    if (params.exposureTexture != nullptr) {
        impl_->evalParams->Set(NVSDK_NGX_Parameter_ExposureTexture, params.exposureTexture);
    }

    const NVSDK_NGX_Result evalRes = impl_->api.evaluateFeature(
        cmdList,
        impl_->featureHandle,
        impl_->evalParams,
        nullptr);
    impl_->lastStatus = evalRes;
    impl_->lastRenderW = renderW;
    impl_->lastRenderH = renderH;
    impl_->lastOutputW = outW;
    impl_->lastOutputH = outH;

    if (NVSDK_NGX_FAILED(evalRes)) {
        impl_->active = false;
        impl_->lastStatusText = "NVSDK_NGX_D3D12_EvaluateFeature failed: " + detail::FormatNgxResult(evalRes);
        return false;
    }

    impl_->forceNextReset = false;
    impl_->active = true;
    impl_->evalCount += 1u;
    impl_->lastStatusText = "OK";
    return true;
}

DlssTelemetry ScarlettDlssBridge::GetTelemetry() const {
    std::lock_guard<std::mutex> lock(mutex_);
    DlssTelemetry t;
    t.available = impl_->lastProbe.available;
    t.initialized = impl_->initialized;
    t.active = impl_->active;
    t.evalCount = impl_->evalCount;
    t.lastStatus = static_cast<uint32_t>(impl_->lastStatus);
    t.qualityMode = impl_->qualityMode;
    t.renderW = impl_->lastRenderW;
    t.renderH = impl_->lastRenderH;
    t.outputW = impl_->lastOutputW;
    t.outputH = impl_->lastOutputH;
    t.lastStatusText = impl_->lastStatusText;
    return t;
}

} // namespace pc_compat::dlss
