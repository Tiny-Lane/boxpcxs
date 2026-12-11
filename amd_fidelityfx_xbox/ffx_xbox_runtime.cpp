#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "../common/scarlett_native_unwrap.h"
#include "../common/win32_module_pinning.h"
#include "ffx_xbox_runtime.h"
#include "ffx_xbox_control.h"
#include "ffx_xbox_game_hook.h"
#include "ffx_xbox_pass_probe.h"
#include "ffx_xbox_compute.h"
#include "ffx_xbox_resources.h"
#include "ffx_xbox_telemetry.h"

#pragma warning(push)
#pragma warning(disable : 4100 4201 4324 4458)
#include "../third_party/fidelityfx/include/ffx_api/ffx_api_loader.h"
#pragma warning(pop)

namespace pc_compat::ffx_xbox {

namespace {

using Microsoft::WRL::ComPtr;

constexpr const wchar_t* kPcFfxDx12DllName = L"amd_fidelityfx_dx12.dll";
constexpr uint64_t kFallbackProviderVersionId = 0x000300010004FF00ull;
constexpr const char* kFallbackProviderVersionName = "3.1.4-xbox-shim-fallback";
constexpr uint32_t kMaxChainNodes = 64u;

bool IsFfxDebugCheckEnabled() noexcept
{
    static const bool kEnabled = ParseEnvBool(L"PC_COMPAT_FFX_DEBUG_CHECK", false);
    return kEnabled;
}

bool IsFfxDisableAutoExposureEnabled() noexcept
{
    static const bool kEnabled = ParseEnvBool(L"PC_COMPAT_FFX_DISABLE_AUTO_EXPOSURE", false);
    return kEnabled;
}

bool IsForceFallbackEnabled() noexcept
{
    InitializeFsrControlConfig();
    return GetFsrRuntimeConfigSnapshot().forceFallback;
}

// ---------------------------------------------------------------------------
// Dynamic PC amd_fidelityfx_dx12.dll Loader
// ---------------------------------------------------------------------------

std::filesystem::path GetModuleDirectory(HMODULE mod)
{
    std::vector<wchar_t> buf(512, L'\0');
    for (;;) {
        const DWORD len = ::GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0u) {
            return {};
        }
        if (len < buf.size() - 1u) {
            return std::filesystem::path(buf.data(), buf.data() + len).parent_path();
        }
        if (buf.size() >= 32768u) {
            return {};
        }
        buf.resize(buf.size() * 2u, L'\0');
    }
}

struct PcFfxRuntime {
    HMODULE module = nullptr;
    ffxFunctions ffx{};
    std::wstring loadedPath;

    bool IsReady() const noexcept
    {
        return module != nullptr &&
               ffx.CreateContext != nullptr &&
               ffx.DestroyContext != nullptr &&
               ffx.Configure != nullptr &&
               ffx.Query != nullptr &&
               ffx.Dispatch != nullptr;
    }
};

std::mutex g_pcRuntimeMutex;
std::atomic<uint32_t> g_pcRuntimeState{0u}; // 0=uninitialized, 1=ready
std::unique_ptr<PcFfxRuntime> g_pcRuntimeOwner;
const PcFfxRuntime* g_pcRuntimePtr = nullptr;

std::unique_ptr<PcFfxRuntime> TryLoadPcFfxRuntimeUnlocked()
{
    std::vector<std::filesystem::path> candidates;
    candidates.reserve(16);

    auto addCandidate = [&candidates](const std::filesystem::path& p) {
        if (p.empty()) {
            return;
        }
        const std::filesystem::path norm = p.lexically_normal();
        for (const auto& existing : candidates) {
            if (existing == norm) {
                return;
            }
        }
        candidates.push_back(norm);
    };

    // 1. Explicit env override
    {
        std::vector<wchar_t> envBuf(1024, L'\0');
        const DWORD envLen = ::GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_FSR_DLL_PATH",
            envBuf.data(),
            static_cast<DWORD>(envBuf.size()));
        if (envLen > 0u && envLen < envBuf.size()) {
            std::filesystem::path envPath(envBuf.data(), envBuf.data() + envLen);
            if (envPath.filename() == kPcFfxDx12DllName) {
                addCandidate(envPath);
            } else {
                addCandidate(envPath / kPcFfxDx12DllName);
            }
        }
    }

    // 2. Module dir (amd_fidelityfx_loader_xbox.dll location) and host EXE dir
    HMODULE selfMod = nullptr;
    std::filesystem::path selfDir;
    if (::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&TryLoadPcFfxRuntimeUnlocked),
            &selfMod) && selfMod != nullptr) {
        selfDir = GetModuleDirectory(selfMod);
    }
    const std::filesystem::path exeDir = GetModuleDirectory(nullptr);

    for (const auto& baseDir : {selfDir, exeDir}) {
        if (baseDir.empty()) {
            continue;
        }
        addCandidate(baseDir / kPcFfxDx12DllName);
        addCandidate(baseDir / L"bin" / kPcFfxDx12DllName);
        addCandidate(baseDir / L".." / L"bin" / kPcFfxDx12DllName);
        addCandidate(baseDir / L".." / L"third_party" / L"fidelityfx" / L"bin" / kPcFfxDx12DllName);
        addCandidate(baseDir / L".." / L".." / L"third_party" / L"fidelityfx" / L"bin" / kPcFfxDx12DllName);
        addCandidate(baseDir / L".." / L".." / L".." / L"third_party" / L"fidelityfx" / L"bin" / kPcFfxDx12DllName);
    }

    // 3. CWD relative search
    std::error_code cwdEc;
    const std::filesystem::path cwd = std::filesystem::current_path(cwdEc);
    if (!cwdEc && !cwd.empty()) {
        addCandidate(cwd / L"bin" / kPcFfxDx12DllName);
        addCandidate(cwd / L"project" / L"boxpcxs" / L"bin" / kPcFfxDx12DllName);
        addCandidate(cwd / L"project" / L"boxpcxs" / L"third_party" / L"fidelityfx" / L"bin" / kPcFfxDx12DllName);
        addCandidate(cwd / L"third_party" / L"fidelityfx" / L"bin" / kPcFfxDx12DllName);
    }

    auto tryLoad = [](const std::filesystem::path& path, DWORD flags) -> std::unique_ptr<PcFfxRuntime> {
        HMODULE mod = ::LoadLibraryExW(path.c_str(), nullptr, flags);
        if (!mod) {
            return nullptr;
        }
        // Pin the module so process teardown never races with DLL unload.
        HMODULE pinned = nullptr;
        if (::GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(mod),
                &pinned)) {
            ::FreeLibrary(mod);
            mod = pinned;
        }
        auto rt = std::make_unique<PcFfxRuntime>();
        rt->module = mod;
        rt->loadedPath = path.wstring();
        ffxLoadFunctions(&rt->ffx, mod);
        if (!rt->IsReady()) {
            return nullptr;
        }
        return rt;
    };

    for (const auto& candidate : candidates) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(candidate, ec) || ec) {
            continue;
        }
        if (auto rt = tryLoad(candidate, LOAD_WITH_ALTERED_SEARCH_PATH)) {
            TracePrintf("[pc_compat][ffx_xbox] Loaded PC SDK runtime: %ls\n", rt->loadedPath.c_str());
            return rt;
        }
    }

    auto fallbackRt = tryLoad(
        std::filesystem::path(kPcFfxDx12DllName),
        LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (fallbackRt) {
        TracePrintf("[pc_compat][ffx_xbox] Loaded PC SDK runtime via search path: %ls\n",
                    fallbackRt->loadedPath.c_str());
    } else {
        TracePrintf("[pc_compat][ffx_xbox] WARNING: PC amd_fidelityfx_dx12.dll not found; fallback mode only.\n");
    }
    return fallbackRt;
}

const PcFfxRuntime* GetPcFfxRuntime() noexcept
{
    if (g_pcRuntimeState.load(std::memory_order_acquire) != 0u) {
        return g_pcRuntimePtr;
    }
    std::lock_guard<std::mutex> lock(g_pcRuntimeMutex);
    if (g_pcRuntimeState.load(std::memory_order_relaxed) == 0u) {
        try {
            g_pcRuntimeOwner = TryLoadPcFfxRuntimeUnlocked();
            g_pcRuntimePtr = g_pcRuntimeOwner.get();
        } catch (...) {
            g_pcRuntimeOwner.reset();
            g_pcRuntimePtr = nullptr;
        }
        g_pcRuntimeState.store(1u, std::memory_order_release);
    }
    return g_pcRuntimePtr;
}

void ProbePcSdkProviderSnapshotIfUnset() noexcept
{
    // Safe to call outside DllMain (e.g. from F1 control panel ffxQuery).
    char provBuf[128]{};
    char dllBuf[512]{};
    ReadProviderSnapshot(provBuf, dllBuf);
    if (std::strcmp(provBuf, "none") != 0 && std::strcmp(dllBuf, "none") != 0) {
        return;
    }
    const PcFfxRuntime* rt = GetPcFfxRuntime();
    if (!rt || !rt->IsReady()) {
        return;
    }
    const char* versionLabel = "pc-sdk-ready";
    uint64_t count = 0u;
    ffxQueryDescGetVersions qCount{};
    qCount.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    qCount.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    qCount.device = nullptr;
    qCount.outputCount = &count;
    if (rt->ffx.Query(nullptr, &qCount.header) == FFX_API_RETURN_OK && count > 0u) {
        std::array<uint64_t, 8> ids{};
        std::array<const char*, 8> names{};
        uint64_t outCount = std::min<uint64_t>(count, ids.size());
        ffxQueryDescGetVersions qList{};
        qList.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        qList.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        qList.device = nullptr;
        qList.outputCount = &outCount;
        qList.versionIds = ids.data();
        qList.versionNames = names.data();
        if (rt->ffx.Query(nullptr, &qList.header) == FFX_API_RETURN_OK &&
            outCount > 0u && names[0] != nullptr && names[0][0] != '\0') {
            versionLabel = names[0];
        }
    }
    UpdateProviderSnapshot(versionLabel, rt->loadedPath);
}

bool DeviceSupportsPcFsr3(ID3D12Device* device) noexcept
{
    if (!device) {
        return false;
    }
    D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_2};
    D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
    const bool smOk =
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
        (sm.HighestShaderModel >= D3D_SHADER_MODEL_6_2);
    const bool uavOk =
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts))) &&
        (opts.TypedUAVLoadAdditionalFormats != FALSE);
    return smOk && uavOk;
}

using PfnCreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);

PfnCreateDXGIFactory1 GetCreateDXGIFactory1Proc() noexcept
{
    static const PfnCreateDXGIFactory1 kProc = []() noexcept -> PfnCreateDXGIFactory1 {
        HMODULE dxgiMod = nullptr;
        constexpr wchar_t kDxgiSuffix[] = L"\\dxgi.dll";
        if (FAILED(pc_compat::LoadPinnedSystem32Module(kDxgiSuffix, ARRAYSIZE(kDxgiSuffix), dxgiMod)) || !dxgiMod) {
            return nullptr;
        }
        return std::bit_cast<PfnCreateDXGIFactory1>(::GetProcAddress(dxgiMod, "CreateDXGIFactory1"));
    }();
    return kProc;
}

bool IsSoftwareWarpAdapter(ID3D12Device* device) noexcept
{
    if (!device) {
        return false;
    }
    const PfnCreateDXGIFactory1 createFactory = GetCreateDXGIFactory1Proc();
    if (!createFactory) {
        return false;
    }
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(createFactory(IID_PPV_ARGS(&factory))) || !factory) {
        return false;
    }
    const LUID luid = device->GetAdapterLuid();
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))) || !adapter) {
        return false;
    }
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(adapter->GetDesc1(&desc))) {
        return false;
    }
    if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) {
        return true;
    }
    // Microsoft Basic Render Driver (WARP)
    return desc.VendorId == 0x1414u && desc.DeviceId == 0x008Cu;
}

uint64_t EstimateUpscalerVramBytes(uint32_t renderW, uint32_t renderH, uint32_t upscaleW, uint32_t upscaleH) noexcept
{
    const uint64_t displayPx = static_cast<uint64_t>(upscaleW) * static_cast<uint64_t>(upscaleH);
    const uint64_t renderPx = static_cast<uint64_t>(renderW) * static_cast<uint64_t>(renderH);
    const uint64_t raw = displayPx * 24ull + renderPx * 12ull + 8ull * 1024ull * 1024ull;
    return (raw + (1024ull * 1024ull - 1ull)) & ~(1024ull * 1024ull - 1ull);
}

// ---------------------------------------------------------------------------
// Provider-independent FSR 3.1 arithmetic queries
// ---------------------------------------------------------------------------

float UpscaleRatioFromQualityMode(uint32_t mode) noexcept
{
    switch (mode) {
    case FFX_UPSCALE_QUALITY_MODE_NATIVEAA:          return 1.0f;
    case FFX_UPSCALE_QUALITY_MODE_QUALITY:           return 1.5f;
    case FFX_UPSCALE_QUALITY_MODE_BALANCED:          return 1.7f;
    case FFX_UPSCALE_QUALITY_MODE_PERFORMANCE:       return 2.0f;
    case FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE: return 3.0f;
    default:                                         return 0.0f;
    }
}

float HaltonSequence(int32_t index, int32_t base) noexcept
{
    // Multiply by the rounded reciprocal each step, as the SDK does.
    const float inverseBase = 1.0f / static_cast<float>(base);
    float f = 1.0f;
    float r = 0.0f;
    int32_t current = index;
    while (current > 0) {
        f *= inverseBase;
        r += f * static_cast<float>(current % base);
        current /= base;
    }
    return r;
}

ffxReturnCode_t QueryUpscaleArithmetic(ffxQueryDescHeader* desc) noexcept
{
    switch (desc->type) {
    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETUPSCALERATIOFROMQUALITYMODE: {
        const auto& query = *reinterpret_cast<ffxQueryDescUpscaleGetUpscaleRatioFromQualityMode*>(desc);
        if (!query.pOutUpscaleRatio) return FFX_API_RETURN_ERROR_PARAMETER;
        *query.pOutUpscaleRatio = UpscaleRatioFromQualityMode(query.qualityMode);
        return FFX_API_RETURN_OK;
    }
    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE: {
        const auto& query = *reinterpret_cast<ffxQueryDescUpscaleGetRenderResolutionFromQualityMode*>(desc);
        if (!query.pOutRenderWidth || !query.pOutRenderHeight) return FFX_API_RETURN_ERROR_PARAMETER;
        const float ratio = UpscaleRatioFromQualityMode(query.qualityMode);
        if (ratio <= 0.0f) return FFX_API_RETURN_ERROR_PARAMETER;
        // Native AA has exact identity dimensions even above the precision of a float.
        *query.pOutRenderWidth = ratio == 1.0f ? query.displayWidth
            : static_cast<uint32_t>(static_cast<float>(query.displayWidth) / ratio);
        *query.pOutRenderHeight = ratio == 1.0f ? query.displayHeight
            : static_cast<uint32_t>(static_cast<float>(query.displayHeight) / ratio);
        return FFX_API_RETURN_OK;
    }
    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT: {
        const auto& query = *reinterpret_cast<ffxQueryDescUpscaleGetJitterPhaseCount*>(desc);
        if (!query.pOutPhaseCount || query.renderWidth == 0u || query.displayWidth == 0u) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        const float ratio = static_cast<float>(query.displayWidth) / static_cast<float>(query.renderWidth);
        const float phaseCount = 8.0f * ratio * ratio;
        if (static_cast<double>(phaseCount) > (std::numeric_limits<int32_t>::max)()) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        // The SDK truncates the positive phase count; e.g. 5/4 has 12 phases.
        *query.pOutPhaseCount = static_cast<int32_t>(phaseCount);
        return FFX_API_RETURN_OK;
    }
    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET: {
        const auto& query = *reinterpret_cast<ffxQueryDescUpscaleGetJitterOffset*>(desc);
        if (!query.pOutX || !query.pOutY || query.phaseCount <= 0) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        // Match the signed remainder used by the SDK; normalizing twice can
        // also overflow when callers use a very large phase count.
        const int32_t sampleIdx = (query.index % query.phaseCount) + 1;
        *query.pOutX = HaltonSequence(sampleIdx, 2) - 0.5f;
        *query.pOutY = HaltonSequence(sampleIdx, 3) - 0.5f;
        return FFX_API_RETURN_OK;
    }
    default:
        return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
}

struct ShimUpscaleContext final : IUnknown {
    static constexpr uint64_t kMagic = 0x58424F5846465833ull; // "XBOXFFX3"

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override { return ReleaseContext(); }

    ULONG ReleaseContext(ffxReturnCode_t* immediateStatus = nullptr,
                         const ffxAllocationCallbacks* immediateCallbacks = nullptr) noexcept
    {
        const ULONG remaining = refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (remaining == 0u) {
            if (pcContext) {
                const auto* callbacks = createdWithMemCb
                    ? (immediateCallbacks ? immediateCallbacks : &savedMemCb) : nullptr;
                const ffxReturnCode_t rc = runtime->ffx.DestroyContext(&pcContext, callbacks);
                if (immediateStatus) *immediateStatus = rc;
                if (rc != FFX_API_RETURN_OK) RecordTelemetryError(rc, "destroy_pc_sdk");
            }
            delete this;
        }
        return remaining;
    }

    HRESULT RetainForPcDispatch(bool wrapped, IScarlettExternalRecordingLifetime* lifetime,
                                ID3D12Resource* scratch = nullptr) noexcept
    {
        if (!wrapped) return S_OK; // Raw D3D12 callers own submission synchronization.
        // A native device using guest allocation callbacks cannot be retired on a wrapped
        // list: callback user data may cease to exist when the public context is destroyed.
        if (!lifetime || createdWithMemCb || usesGuestMessageCallback) return E_NOINTERFACE;
        const HRESULT pinHr = PinFfxRecordingLeaseModule();
        if (FAILED(pinHr)) return pinHr;
        const HRESULT retainHr = lifetime->RetainExternalRecordingObject(this);
        if (FAILED(retainHr) || !scratch) return retainHr;
        return lifetime->RetainExternalRecordingObject(scratch);
    }

    std::atomic<ULONG> refs{1u};
    uint64_t magic = kMagic;
    const PcFfxRuntime* runtime = nullptr;
    ffxContext pcContext = nullptr;
    ComPtr<ID3D12Device> nativeDevice;
    uint32_t maxRenderWidth = 0u;
    uint32_t maxRenderHeight = 0u;
    uint32_t maxUpscaleWidth = 0u;
    uint32_t maxUpscaleHeight = 0u;
    uint32_t pcMaxRenderWidth = 0u;
    uint32_t pcMaxRenderHeight = 0u;
    uint32_t createFlags = 0u;
    uint64_t negotiatedVersionId = kFallbackProviderVersionId;
    std::string providerVersionName = kFallbackProviderVersionName;
    bool fallbackMode = false;
    bool isWarpAdapter = false;
    bool fallbackAllowed = false;
    bool createdWithMemCb = false;
    bool usesGuestMessageCallback = false;
    bool passProbeEnabled = false;
    std::wstring passProbeLogPath;
    std::atomic<uint64_t> passProbeSeq{0u};
    ffxAllocationCallbacks savedMemCb{};

    // Protected by mutex_
    std::mutex mutex;
    ComPtr<ID3D12Resource> uavScratch;
    D3D12_RESOURCE_DESC uavScratchDesc{};
    FfxInputScratch depthInput;
    std::array<FfxInputScratch, 2u> packedColorInputs;
    PfnBoxPcXsTagUpscalerResourceV1 tagUpscalerResource = nullptr;
    // The SDK requires the translated create chain to stay live until destroy.
    ffxCreateContextDescUpscale pcCreateDesc{};
    ffxCreateBackendDX12Desc pcBackendDesc{};
    ffxOverrideVersion pcOverrideDesc{};
    bool hasDispatchedPcSdk = false;
    uint32_t lastDispatchedRenderW = 0u;
    uint32_t lastDispatchedRenderH = 0u;
    uint32_t lastDispatchedUpscaleW = 0u;
    uint32_t lastDispatchedUpscaleH = 0u;
    FfxNativeComputePasses computePasses;
};

ShimUpscaleContext* UnwrapShimContext(ffxContext* context) noexcept
{
    if (!context || !*context) {
        return nullptr;
    }
    auto* ctx = static_cast<ShimUpscaleContext*>(*context);
    if (ctx->magic != ShimUpscaleContext::kMagic) {
        return nullptr;
    }
    return ctx;
}

bool IsValidPcProviderVersionId(const PcFfxRuntime* rt, ID3D12Device* nativeDevice, uint64_t versionId) noexcept
{
    if (!rt || !rt->IsReady() || versionId == 0u) {
        return false;
    }
    uint64_t count = 0u;
    ffxQueryDescGetVersions qCount{};
    qCount.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    qCount.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    qCount.device = nativeDevice;
    qCount.outputCount = &count;
    if (rt->ffx.Query(nullptr, &qCount.header) != FFX_API_RETURN_OK || count == 0u) {
        return false;
    }
    std::array<uint64_t, 32> ids{};
    const uint64_t clamped = std::min<uint64_t>(count, ids.size());
    uint64_t outCount = clamped;
    ffxQueryDescGetVersions qList{};
    qList.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    qList.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    qList.device = nativeDevice;
    qList.outputCount = &outCount;
    qList.versionIds = ids.data();
    if (rt->ffx.Query(nullptr, &qList.header) != FFX_API_RETURN_OK) {
        return false;
    }
    for (uint64_t i = 0u; i < std::min(outCount, clamped); ++i) {
        if (ids[static_cast<size_t>(i)] == versionId) {
            return true;
        }
    }
    return false;
}

} // namespace

// ---------------------------------------------------------------------------
// Public Shim Implementations
// ---------------------------------------------------------------------------

ffxReturnCode_t ShimFfxCreateContext(
    ffxContext* context,
    ffxCreateContextDescHeader* desc,
    const ffxAllocationCallbacks* memCb) noexcept
{
    if (!context || !desc) {
        g_telemetry.createFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "create_param");
        MaybeFlushTelemetryFile(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    *context = nullptr;

    const ffxCreateContextDescUpscale* srcUpscale = nullptr;
    void* rawDevicePtr = nullptr;
    bool sawBackendDesc = false;
    bool hasOverrideVersion = false;
    bool hasXboxVersion = false;
    uint64_t overrideVersionId = 0u;
    uint32_t xboxUpscaleApiVersion = 0u;
    auto failCreate = [](ffxReturnCode_t code, const char* stage) noexcept {
        g_telemetry.createFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(code, stage);
        MaybeFlushTelemetryFile(true);
        return code;
    };

    const ffxApiHeader* node = desc;
    uint32_t steps = 0;
    for (; node && steps < kMaxChainNodes; ++steps, node = node->pNext) {
        switch (node->type) {
        case FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE:
            if (srcUpscale) return failCreate(FFX_API_RETURN_ERROR_PARAMETER, "create_duplicate_upscale");
            srcUpscale = reinterpret_cast<const ffxCreateContextDescUpscale*>(node);
            break;
        case FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12:
        case kFfxApiCreateContextDescTypeBackendDx12Xbox: {
            if (sawBackendDesc) return failCreate(FFX_API_RETURN_ERROR_PARAMETER, "create_duplicate_backend");
            const auto* backend = reinterpret_cast<const ffxCreateBackendDX12Desc*>(node);
            rawDevicePtr = backend->device;
            sawBackendDesc = true;
            break;
        }
        case FFX_API_DESC_TYPE_OVERRIDE_VERSION: {
            if (hasOverrideVersion) return failCreate(FFX_API_RETURN_ERROR_PARAMETER, "create_duplicate_override");
            const auto* ov = reinterpret_cast<const ffxOverrideVersion*>(node);
            hasOverrideVersion = true;
            overrideVersionId = ov->versionId;
            break;
        }
        case kFfxApiCreateContextDescTypeUpscaleVersion: {
            if (hasXboxVersion) return failCreate(FFX_API_RETURN_ERROR_PARAMETER, "create_duplicate_xbox_version");
            const auto* ver = reinterpret_cast<const FfxCreateContextDescUpscaleVersion*>(node);
            xboxUpscaleApiVersion = ver->version;
            hasXboxVersion = true;
            g_telemetry.strippedXboxDescs.fetch_add(1u, std::memory_order_relaxed);
            break;
        }
        default:
            return failCreate(FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE, "create_unknown_desc");
        }
    }
    if (node) return failCreate(FFX_API_RETURN_ERROR_PARAMETER, "create_chain_limit");
    if (memCb && (!memCb->alloc || !memCb->dealloc))
        return failCreate(FFX_API_RETURN_ERROR_PARAMETER, "create_allocator");

    if (!srcUpscale) {
        g_telemetry.createFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE, "create_no_upscale_desc");
        MaybeFlushTelemetryFile(true);
        return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
    if (!sawBackendDesc || !rawDevicePtr ||
        srcUpscale->maxRenderSize.width == 0u || srcUpscale->maxRenderSize.height == 0u ||
        srcUpscale->maxUpscaleSize.width == 0u || srcUpscale->maxUpscaleSize.height == 0u) {
        g_telemetry.createFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "create_backend_param");
        MaybeFlushTelemetryFile(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    EnsureFfxTitleHooksLoadedOutsideDllMain();
    ComPtr<ID3D12Device> nativeDevice;
    bool wasWrappedDevice = false;
    if (!pc_compat::UnwrapScarlettNativeDevice(rawDevicePtr, nativeDevice, &wasWrappedDevice) || !nativeDevice) {
        TracePrintf("[pc_compat][ffx_xbox] Failed to unwrap ID3D12Device* %p\n", rawDevicePtr);
        g_telemetry.createFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "create_unwrap_device");
        MaybeFlushTelemetryFile(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    if (wasWrappedDevice) {
        g_telemetry.unwrappedDevices.fetch_add(1u, std::memory_order_relaxed);
    }

    auto* wrapper = new (std::nothrow) ShimUpscaleContext();
    if (!wrapper) {
        g_telemetry.createFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_MEMORY, "create_oom");
        MaybeFlushTelemetryFile(true);
        return FFX_API_RETURN_ERROR_MEMORY;
    }

    wrapper->runtime = GetPcFfxRuntime();
    wrapper->nativeDevice = nativeDevice;
    // The accounting object belongs to d3d12_xs, not this DLL's copy of its headers.
    if (wasWrappedDevice) {
        if (const HMODULE d3d12Xs = ::GetModuleHandleW(L"d3d12_xs.dll")) {
            const auto tag = reinterpret_cast<PfnBoxPcXsTagUpscalerResourceV1>(
                ::GetProcAddress(d3d12Xs, "BoxPcXsTagUpscalerResourceV1"));
            if (tag && pc_compat::PinModuleContainingAddress(reinterpret_cast<const void*>(tag))) {
                wrapper->tagUpscalerResource = tag;
            }
        }
    }
    wrapper->maxRenderWidth = srcUpscale->maxRenderSize.width;
    wrapper->maxRenderHeight = srcUpscale->maxRenderSize.height;
    wrapper->maxUpscaleWidth = srcUpscale->maxUpscaleSize.width;
    wrapper->maxUpscaleHeight = srcUpscale->maxUpscaleSize.height;
    wrapper->pcMaxRenderWidth = std::min(srcUpscale->maxRenderSize.width, srcUpscale->maxUpscaleSize.width);
    wrapper->pcMaxRenderHeight = std::min(srcUpscale->maxRenderSize.height, srcUpscale->maxUpscaleSize.height);
    uint32_t effectiveCreateFlags = srcUpscale->flags & kFfxApiUpscaleCreateFlagsPcMask;
    if (IsFfxDisableAutoExposureEnabled()) {
        effectiveCreateFlags &= ~static_cast<uint32_t>(FFX_UPSCALE_ENABLE_AUTO_EXPOSURE);
    }
    if (IsFfxDebugCheckEnabled()) {
        effectiveCreateFlags |= static_cast<uint32_t>(FFX_UPSCALE_ENABLE_DEBUG_CHECKING);
    }
    wrapper->createFlags = effectiveCreateFlags;
    wrapper->passProbeEnabled = ResolvePassProbeLogPath(wrapper->passProbeLogPath);
    g_telemetry.lastRawCreateFlags.store(srcUpscale->flags, std::memory_order_relaxed);
    g_telemetry.lastCreateFlags.store(wrapper->createFlags, std::memory_order_relaxed);
    InitializeFsrControlConfig();
    RecordBootRenderResolutionBounds(
        wrapper->maxRenderWidth, wrapper->maxRenderHeight,
        wrapper->maxUpscaleWidth, wrapper->maxUpscaleHeight);
    if (memCb && !wasWrappedDevice) {
        wrapper->createdWithMemCb = true;
        wrapper->savedMemCb = *memCb;
    }

    const bool forceFallback = IsForceFallbackEnabled();
    const bool isWarpAdapter = IsSoftwareWarpAdapter(nativeDevice.Get());
    const bool deviceSupportsPcFsr3 = DeviceSupportsPcFsr3(nativeDevice.Get());
    // Fallback mode is strictly gated to explicit forceFallback, WARP software
    // adapters, or GPUs lacking PC FSR 3.1.4 hardware prerequisites. Production
    // HW GPUs must never silently fall back if amd_fidelityfx_dx12.dll fails.
    const bool fallbackAllowed = forceFallback || isWarpAdapter || !deviceSupportsPcFsr3;
    wrapper->isWarpAdapter = isWarpAdapter;
    wrapper->fallbackAllowed = fallbackAllowed;

    const bool canTryPcSdk =
        wrapper->runtime != nullptr &&
        wrapper->runtime->IsReady() &&
        !forceFallback &&
        deviceSupportsPcFsr3;

    if (canTryPcSdk) {
        auto& pcBackend = wrapper->pcBackendDesc;
        pcBackend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        pcBackend.header.pNext = nullptr;
        pcBackend.device = nativeDevice.Get();

        auto& pcOverride = wrapper->pcOverrideDesc;
        if (hasOverrideVersion &&
            IsValidPcProviderVersionId(wrapper->runtime, nativeDevice.Get(), overrideVersionId)) {
            pcOverride.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
            pcOverride.header.pNext = nullptr;
            pcOverride.versionId = overrideVersionId;
            pcBackend.header.pNext = &pcOverride.header;
        }

        auto& pcUpscale = wrapper->pcCreateDesc;
        pcUpscale.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        pcUpscale.header.pNext = &pcBackend.header;
        pcUpscale.flags = wrapper->createFlags;
        pcUpscale.maxUpscaleSize = srcUpscale->maxUpscaleSize;
        pcUpscale.maxRenderSize.width = wrapper->pcMaxRenderWidth;
        pcUpscale.maxRenderSize.height = wrapper->pcMaxRenderHeight;
        // Wrapped SDK state can outlive the public guest handle and its callbacks.
        // Keep the SDK allocator and diagnostics PC-owned when using the wrapped device.
        wrapper->usesGuestMessageCallback = !wasWrappedDevice && srcUpscale->fpMessage;
        pcUpscale.fpMessage = wrapper->usesGuestMessageCallback
            ? srcUpscale->fpMessage : &ShimFfxMessageCallback;

        ffxContext pcCtx = nullptr;
        const ffxReturnCode_t rc = wrapper->runtime->ffx.CreateContext(
            &pcCtx,
            &pcUpscale.header,
            wrapper->createdWithMemCb ? &wrapper->savedMemCb : nullptr);
        if (rc == FFX_API_RETURN_OK && pcCtx != nullptr) {
            wrapper->pcContext = pcCtx;
            wrapper->fallbackMode = false;

            ffxQueryGetProviderVersion prov{};
            prov.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
            if (wrapper->runtime->ffx.Query(&wrapper->pcContext, &prov.header) == FFX_API_RETURN_OK) {
                wrapper->negotiatedVersionId = prov.versionId;
                if (prov.versionName && prov.versionName[0] != '\0') {
                    wrapper->providerVersionName = prov.versionName;
                }
            }

            g_telemetry.createSdkOk.fetch_add(1u, std::memory_order_relaxed);
            g_telemetry.lastRenderW.store(wrapper->maxRenderWidth, std::memory_order_relaxed);
            g_telemetry.lastRenderH.store(wrapper->maxRenderHeight, std::memory_order_relaxed);
            g_telemetry.lastDisplayW.store(wrapper->maxUpscaleWidth, std::memory_order_relaxed);
            g_telemetry.lastDisplayH.store(wrapper->maxUpscaleHeight, std::memory_order_relaxed);
            UpdateProviderSnapshot(
                wrapper->providerVersionName.c_str(),
                wrapper->runtime ? wrapper->runtime->loadedPath : std::wstring{});
            MaybeFlushTelemetryFile(true);
            TracePrintf(
                "[pc_compat][ffx_xbox] ffxCreateContext PC SDK OK (%ux%u -> %ux%u, flags=0x%X->0x%X, xboxApiVer=0x%X, provider=%s)\n",
                wrapper->maxRenderWidth, wrapper->maxRenderHeight,
                wrapper->maxUpscaleWidth, wrapper->maxUpscaleHeight,
                srcUpscale->flags, wrapper->createFlags,
                xboxUpscaleApiVersion,
                wrapper->providerVersionName.c_str());

            *context = wrapper;
            return FFX_API_RETURN_OK;
        }

        const ffxReturnCode_t errCode =
            (rc != FFX_API_RETURN_OK) ? rc : FFX_API_RETURN_ERROR_RUNTIME_ERROR;
        if (!fallbackAllowed) {
            TracePrintf(
                "[pc_compat][ffx_xbox] PC ffxCreateContext failed rc=%u (%ux%u -> %ux%u) on HW GPU; fallback disabled in production.\n",
                static_cast<unsigned>(errCode),
                wrapper->maxRenderWidth, wrapper->maxRenderHeight,
                wrapper->maxUpscaleWidth, wrapper->maxUpscaleHeight);
            delete wrapper;
            return failCreate(errCode, "create_pc_sdk");
        }
        RecordTelemetryError(errCode, "create_pc_sdk");
        TracePrintf(
            "[pc_compat][ffx_xbox] PC ffxCreateContext returned rc=%u (%ux%u -> %ux%u); activating fallback mode (warp=%d).\n",
            static_cast<unsigned>(errCode),
            wrapper->maxRenderWidth, wrapper->maxRenderHeight,
            wrapper->maxUpscaleWidth, wrapper->maxUpscaleHeight,
            isWarpAdapter ? 1 : 0);
    } else if (!fallbackAllowed) {
        TracePrintf(
            "[pc_compat][ffx_xbox] PC amd_fidelityfx_dx12.dll unavailable on HW GPU (%ux%u -> %ux%u); fallback disabled in production.\n",
            wrapper->maxRenderWidth, wrapper->maxRenderHeight,
            wrapper->maxUpscaleWidth, wrapper->maxUpscaleHeight);
        delete wrapper;
        return failCreate(FFX_API_RETURN_NO_PROVIDER, "create_no_pc_sdk");
    }

    // Explicitly gated fallback mode (forceFallback, WARP adapter, or GPU lacking SM 6.2 / TypedUAVLoad)
    wrapper->fallbackMode = true;
    g_telemetry.createFallbackOk.fetch_add(1u, std::memory_order_relaxed);
    g_telemetry.lastRenderW.store(wrapper->maxRenderWidth, std::memory_order_relaxed);
    g_telemetry.lastRenderH.store(wrapper->maxRenderHeight, std::memory_order_relaxed);
    g_telemetry.lastDisplayW.store(wrapper->maxUpscaleWidth, std::memory_order_relaxed);
    g_telemetry.lastDisplayH.store(wrapper->maxUpscaleHeight, std::memory_order_relaxed);
    UpdateProviderSnapshot(
        wrapper->providerVersionName.c_str(),
        wrapper->runtime ? wrapper->runtime->loadedPath : std::wstring{});
    MaybeFlushTelemetryFile(true);
    TracePrintf(
        "[pc_compat][ffx_xbox] ffxCreateContext fallback mode (%ux%u -> %ux%u, xboxApiVer=0x%X)\n",
        wrapper->maxRenderWidth, wrapper->maxRenderHeight,
        wrapper->maxUpscaleWidth, wrapper->maxUpscaleHeight,
        xboxUpscaleApiVersion);
    *context = wrapper;
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ShimFfxDestroyContext(
    ffxContext* context,
    const ffxAllocationCallbacks* memCb) noexcept
{
    ShimUpscaleContext* ctx = UnwrapShimContext(context);
    if (!ctx) {
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "destroy_param");
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    ctx->magic = 0ull;
    *context = nullptr;
    // Wrapped recordings (including a replayable closed list) now own all outstanding
    // references. A synchronous last release reports errors to the caller as before.
    ffxReturnCode_t rc = FFX_API_RETURN_OK;
    ctx->ReleaseContext(&rc, memCb);
    g_telemetry.destroyOk.fetch_add(1u, std::memory_order_relaxed);
    MaybeFlushTelemetryFile(true);
    return rc;
}

namespace {

ffxReturnCode_t ShimFfxConfigureImpl(
    ffxContext* context,
    const ffxConfigureDescHeader* desc) noexcept
{
    if (!desc) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    EnsureFfxTitleHooksLoadedOutsideDllMain();

    // pc_compat F1 control panel / runtime configuration descriptor
    if (desc->type == kFfxApiConfigureDescTypePcCompatControl) {
        const auto* ctrl = reinterpret_cast<const FfxConfigureDescPcCompatControl*>(desc);
        if (!ApplyControlUpdate(*ctrl)) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        MaybeFlushTelemetryFile(true);
        return FFX_API_RETURN_OK;
    }

    // pc_compat live internal resolution scale descriptor
    if (desc->type == kFfxApiConfigureDescTypePcCompatResScale) {
        auto* cfg = const_cast<FfxConfigureDescPcCompatResScale*>(
            reinterpret_cast<const FfxConfigureDescPcCompatResScale*>(desc));
        if (cfg->structSize < sizeof(FfxConfigureDescPcCompatResScale)) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        bool ok = false;
        if (cfg->useQualityMode != 0u) {
            if (cfg->qualityPreset > static_cast<uint32_t>(FsrQualityPreset::UltraPerformance)) {
                return FFX_API_RETURN_ERROR_PARAMETER;
            }
            ok = ApplyGameQualityPresetLive(
                static_cast<FsrQualityPreset>(cfg->qualityPreset),
                cfg->persistConfig != 0u,
                &cfg->outState);
        } else {
            ok = ApplyGameResolutionScaleLive(
                cfg->renderScale,
                cfg->persistConfig != 0u,
                &cfg->outState);
        }
        if (!ok) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        MaybeFlushTelemetryFile(true);
        return FFX_API_RETURN_OK;
    }

    // Global debug configuration must report the actual provider result.
    if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1 ||
        desc->type == kFfxApiConfigureDescTypeGlobalDebug2) {
        const PcFfxRuntime* rt = GetPcFfxRuntime();
        if (!rt || !rt->IsReady()) {
            return FFX_API_RETURN_NO_PROVIDER;
        }
        if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1) {
            return rt->ffx.Configure(nullptr, desc);
        }
        const auto* dbg2 = reinterpret_cast<const FfxConfigureDescGlobalDebug2*>(desc);
        ffxConfigureDescGlobalDebug1 dbg1{};
        dbg1.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1;
        dbg1.fpMessage = dbg2->fpMessage;
        dbg1.debugLevel = dbg2->debugLevel;
        return rt->ffx.Configure(nullptr, &dbg1.header);
    }

    ShimUpscaleContext* ctx = UnwrapShimContext(context);
    if (!ctx) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE) {
        const auto* kv = reinterpret_cast<const ffxConfigureDescUpscaleKeyValue*>(desc);
        if (kv->key > FFX_API_CONFIGURE_UPSCALE_KEY_FMINDISOCCLUSIONACCUMULATION) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        if (ctx->fallbackMode || !ctx->pcContext || !ctx->runtime || !ctx->runtime->IsReady()) {
            return FFX_API_RETURN_NO_PROVIDER;
        }
        ffxConfigureDescUpscaleKeyValue cleanKv = *kv;
        cleanKv.header.pNext = nullptr;
        std::lock_guard<std::mutex> ctxLock(ctx->mutex);
        return ctx->runtime->ffx.Configure(&ctx->pcContext, &cleanKv.header);
    }

    if (!ctx->fallbackMode && ctx->pcContext != nullptr && ctx->runtime && ctx->runtime->IsReady()) {
        std::lock_guard<std::mutex> ctxLock(ctx->mutex);
        return ctx->runtime->ffx.Configure(&ctx->pcContext, desc);
    }
    return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
}

ffxReturnCode_t ShimFfxQueryImpl(
    ffxContext* context,
    ffxQueryDescHeader* desc) noexcept
{
    if (!desc) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    ShimUpscaleContext* ctx = context ? UnwrapShimContext(context) : nullptr;
    if (context && !ctx) {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    // These descriptors only carry arithmetic inputs, independent of the
    // live PC context, module loading, and recording retirement.
    const ffxReturnCode_t arithmetic = QueryUpscaleArithmetic(desc);
    if (arithmetic != FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE) return arithmetic;

    const PcFfxRuntime* rt = ctx ? ctx->runtime : GetPcFfxRuntime();
    ffxContext* pcCtxPtr = (ctx && !ctx->fallbackMode && ctx->pcContext != nullptr) ? &ctx->pcContext : nullptr;
    auto forwardQuery = [ctx, rt, pcCtxPtr](ffxQueryDescHeader* hdr) noexcept -> ffxReturnCode_t {
        if (pcCtxPtr) {
            std::lock_guard<std::mutex> ctxLock(ctx->mutex);
            return rt->ffx.Query(pcCtxPtr, hdr);
        }
        return rt->ffx.Query(nullptr, hdr);
    };

    EnsureFfxTitleHooksLoadedOutsideDllMain();
    switch (desc->type) {
    case kFfxApiQueryDescTypePcCompatStatus: {
        auto* st = reinterpret_cast<FfxQueryDescPcCompatStatus*>(desc);
        if (st->structSize < sizeof(FfxQueryDescPcCompatStatus)) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        ProbePcSdkProviderSnapshotIfUnset();
        const FsrRuntimeConfigSnapshot cfg = GetFsrRuntimeConfigSnapshot();
        st->attached = g_telemetry.attached.load(std::memory_order_relaxed);
        st->gameHookInstalled = IsGameFsrSelectionHookInstalled() ? 1u : 0u;
        st->configuredMode = static_cast<uint32_t>(cfg.mode);
        st->configuredQuality = static_cast<uint32_t>(cfg.quality);
        st->bootQuality = static_cast<uint32_t>(cfg.bootQuality);
        st->qualityRestartRequired =
            (cfg.bootQualityLocked && cfg.quality != cfg.bootQuality) ? 1u : 0u;
        st->forceFallback = cfg.forceFallback ? 1u : 0u;
        st->sharpnessOverride = cfg.sharpnessOverride;
        st->renderWidth = g_telemetry.lastRenderW.load(std::memory_order_relaxed);
        st->renderHeight = g_telemetry.lastRenderH.load(std::memory_order_relaxed);
        st->displayWidth = g_telemetry.lastDisplayW.load(std::memory_order_relaxed);
        st->displayHeight = g_telemetry.lastDisplayH.load(std::memory_order_relaxed);
        st->lastError = g_telemetry.lastError.load(std::memory_order_relaxed);
        st->createSdkOk = g_telemetry.createSdkOk.load(std::memory_order_relaxed);
        st->createFallbackOk = g_telemetry.createFallbackOk.load(std::memory_order_relaxed);
        st->createFail = g_telemetry.createFail.load(std::memory_order_relaxed);
        st->queryOk = g_telemetry.queryOk.load(std::memory_order_relaxed);
        st->dispatchSdkOk = g_telemetry.dispatchSdkOk.load(std::memory_order_relaxed);
        st->dispatchFallbackOk = g_telemetry.dispatchFallbackOk.load(std::memory_order_relaxed);
        st->dispatchBypassOk = g_telemetry.dispatchBypassOk.load(std::memory_order_relaxed);
        st->dispatchFail = g_telemetry.dispatchFail.load(std::memory_order_relaxed);
        const char* failStage = g_telemetry.lastFailStage.load(std::memory_order_relaxed);
        std::snprintf(st->lastFailStage, sizeof(st->lastFailStage), "%s",
                      (failStage && failStage[0] != '\0') ? failStage : "none");
        ReadProviderSnapshot(st->providerName, st->dllPath);
        CopyConfigPathUtf8(st->configPath, sizeof(st->configPath));
        return FFX_API_RETURN_OK;
    }

    case kFfxApiQueryDescTypePcCompatResScale: {
        auto* q = reinterpret_cast<FfxQueryDescPcCompatResScale*>(desc);
        if (q->state.structSize != 0u &&
            q->state.structSize < sizeof(PcCompatFfxResolutionState)) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        if (!QueryGameResolutionScaleState(q->state)) {
            return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
        }
        return FFX_API_RETURN_OK;
    }

    case FFX_API_QUERY_DESC_TYPE_GET_VERSIONS: {
        auto* q = reinterpret_cast<ffxQueryDescGetVersions*>(desc);
        if (!q->outputCount) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }

        ComPtr<ID3D12Device> nativeDev;
        void* queryDevice = q->device;
        if (queryDevice) {
            bool wrapped = false;
            if (pc_compat::UnwrapScarlettNativeDevice(queryDevice, nativeDev, &wrapped) && nativeDev) {
                queryDevice = nativeDev.Get();
                if (wrapped) {
                    g_telemetry.unwrappedDevices.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        }

        const bool forceFallback = IsForceFallbackEnabled();
        const bool isWarp = nativeDev ? IsSoftwareWarpAdapter(nativeDev.Get()) : false;
        const bool supportsPc = !nativeDev || DeviceSupportsPcFsr3(nativeDev.Get());
        const bool fallbackAllowed = forceFallback || isWarp || !supportsPc;

        if (!forceFallback && rt && rt->IsReady() && supportsPc) {
            ffxQueryDescGetVersions pcQ = *q;
            pcQ.header.pNext = nullptr;
            pcQ.device = queryDevice;
            const uint64_t inputCap = *q->outputCount;
            const ffxReturnCode_t rc = rt->ffx.Query(nullptr, &pcQ.header);
            if (rc == FFX_API_RETURN_OK && *q->outputCount > 0u) {
                return FFX_API_RETURN_OK;
            }
            *q->outputCount = inputCap;
        }

        // Fallback single version entry is strictly gated to forceFallback / WARP / unsupported GPUs
        if (fallbackAllowed &&
            (q->createDescType == FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE || q->createDescType == 0u)) {
            const uint64_t cap = *q->outputCount;
            if (cap == 0u || (!q->versionIds && !q->versionNames)) {
                *q->outputCount = 1u;
                return FFX_API_RETURN_OK;
            }
            if (q->versionIds) {
                q->versionIds[0] = kFallbackProviderVersionId;
            }
            if (q->versionNames) {
                q->versionNames[0] = kFallbackProviderVersionName;
            }
            *q->outputCount = 1u;
            return FFX_API_RETURN_OK;
        }
        *q->outputCount = 0u;
        return FFX_API_RETURN_NO_PROVIDER;
    }

    case FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION: {
        auto* q = reinterpret_cast<ffxQueryGetProviderVersion*>(desc);
        if (!ctx) {
            q->versionId = 0u;
            q->versionName = nullptr;
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        if (pcCtxPtr && rt && rt->IsReady()) {
            ffxQueryGetProviderVersion pcQ{};
            pcQ.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
            const ffxReturnCode_t rc = forwardQuery(&pcQ.header);
            if (rc == FFX_API_RETURN_OK) {
                q->versionId = pcQ.versionId;
                q->versionName = pcQ.versionName;
                return FFX_API_RETURN_OK;
            }
        }
        q->versionId = ctx->negotiatedVersionId;
        q->versionName = ctx->providerVersionName.c_str();
        return FFX_API_RETURN_OK;
    }

    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE: {
        auto* q = reinterpret_cast<ffxQueryDescUpscaleGetGPUMemoryUsage*>(desc);
        if (!q->gpuMemoryUsageUpscaler) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        if (pcCtxPtr && rt && rt->IsReady()) {
            ffxQueryDescUpscaleGetGPUMemoryUsage pcQ = *q;
            pcQ.header.pNext = nullptr;
            if (forwardQuery(&pcQ.header) == FFX_API_RETURN_OK) {
                return FFX_API_RETURN_OK;
            }
        }
        if (ctx) {
            q->gpuMemoryUsageUpscaler->totalUsageInBytes =
                EstimateUpscalerVramBytes(ctx->maxRenderWidth, ctx->maxRenderHeight,
                                          ctx->maxUpscaleWidth, ctx->maxUpscaleHeight);
            q->gpuMemoryUsageUpscaler->aliasableUsageInBytes = 0u;
            return FFX_API_RETURN_OK;
        }
        // The v1 descriptor has no dimensions or device without a context.
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    case kFfxApiQueryDescTypeUpscaleGetGpuMemoryUsageV2: {
        auto* q = reinterpret_cast<FfxQueryDescUpscaleGetGpuMemoryUsageV2*>(desc);
        if (!q->gpuMemoryUsageUpscaler) {
            return FFX_API_RETURN_ERROR_PARAMETER;
        }
        q->gpuMemoryUsageUpscaler->totalUsageInBytes =
            EstimateUpscalerVramBytes(q->maxRenderSize.width, q->maxRenderSize.height,
                                      q->maxUpscaleSize.width, q->maxUpscaleSize.height);
        q->gpuMemoryUsageUpscaler->aliasableUsageInBytes = 0u;
        return FFX_API_RETURN_OK;
    }

    case kFfxApiQueryDescTypeUpscaleXboxExtendedA: {
        // The Xbox extension layout is known, but its result semantics have
        // no verified PC provider mapping. Leave caller outputs untouched.
        return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }

    default:
        if (rt && rt->IsReady()) {
            return forwardQuery(desc);
        }
        return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
}

} // namespace

ffxReturnCode_t ShimFfxConfigure(
    ffxContext* context,
    const ffxConfigureDescHeader* desc) noexcept
{
    const ffxReturnCode_t rc = ShimFfxConfigureImpl(context, desc);
    if (rc == FFX_API_RETURN_OK) {
        g_telemetry.configureOk.fetch_add(1u, std::memory_order_relaxed);
    } else {
        RecordTelemetryError(rc, "configure");
    }
    return rc;
}

ffxReturnCode_t ShimFfxQuery(
    ffxContext* context,
    ffxQueryDescHeader* desc) noexcept
{
    const ffxReturnCode_t rc = ShimFfxQueryImpl(context, desc);
    if (rc == FFX_API_RETURN_OK) {
        g_telemetry.queryOk.fetch_add(1u, std::memory_order_relaxed);
        if (desc && desc->type != kFfxApiQueryDescTypePcCompatStatus) {
            FlushAfterQuery();
        }
    } else {
        RecordTelemetryError(rc, "query");
    }
    return rc;
}

namespace {

ffxReturnCode_t DispatchGenerateReactiveMask(
    ShimUpscaleContext* ctx,
    const ffxDispatchDescUpscaleGenerateReactiveMask* src) noexcept
{
    // Spatial fallback does not generate a reactive mask; do not claim GPU work.
    if (ctx->fallbackMode || !ctx->pcContext || !ctx->runtime || !ctx->runtime->IsReady()) {
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_NO_PROVIDER, "reactive_no_provider");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_NO_PROVIDER;
    }

    ScarlettExternalPassBindings pass;
    if (!TryQueryScarlettExternalPassContext(src->commandList, pass)) {
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "reactive_unwrap_cmd");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    const bool wrappedCmd = pass.context != nullptr;
    if (wrappedCmd) {
        g_telemetry.unwrappedCmdLists.fetch_add(1u, std::memory_order_relaxed);
    }

    const auto& nativeCmdList = pass.native;
    auto* const notifier = pass.notifier;
    auto* const resourceScope = pass.resourceScope;
    auto* const recordingLifetime = pass.recordingLifetime;
    pc_compat::ScopedExternalNativeComputePass passScope(notifier);
    const bool forceCommon = (notifier && notifier->UsesCommonRestingResourceState() != FALSE);

    ComPtr<ID3D12Resource> nativeOpaque;
    ComPtr<ID3D12Resource> nativePre;
    ComPtr<ID3D12Resource> nativeOut;
    bool w0 = false, w1 = false, w2 = false;
    if (!pc_compat::UnwrapScarlettNativeResource(src->colorOpaqueOnly.resource, nativeOpaque, &w0) ||
        !pc_compat::UnwrapScarlettNativeResource(src->colorPreUpscale.resource, nativePre, &w1) ||
        !pc_compat::UnwrapScarlettNativeResource(src->outReactive.resource, nativeOut, &w2)) {
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "reactive_unwrap_res");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    g_telemetry.unwrappedResources.fetch_add(
        static_cast<uint64_t>(w0) + static_cast<uint64_t>(w1) + static_cast<uint64_t>(w2),
        std::memory_order_relaxed);

    const uint32_t opaqueState = forceCommon
        ? FFX_API_RESOURCE_STATE_COMMON
        : (src->colorOpaqueOnly.state ? src->colorOpaqueOnly.state : FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t preState = forceCommon
        ? FFX_API_RESOURCE_STATE_COMMON
        : (src->colorPreUpscale.state ? src->colorPreUpscale.state : FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t outState = forceCommon
        ? FFX_API_RESOURCE_STATE_COMMON
        : (src->outReactive.state ? src->outReactive.state : FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);

    const auto opaqueDesc = nativeOpaque->GetDesc();
    const auto preDesc = nativePre->GetDesc();
    const auto outDesc = nativeOut->GetDesc();
    const bool unpackOpaque = NeedsPackedHdrUnpack(opaqueDesc.Format, src->colorOpaqueOnly);
    const bool unpackPre = NeedsPackedHdrUnpack(preDesc.Format, src->colorPreUpscale);

    ffxReturnCode_t rc = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    const char* failStage = "reactive_pc_sdk";
    uint32_t effOpaqueState = opaqueState;
    uint32_t effPreState = preState;
    uint32_t effOutState = outState;
    const uint64_t probeStartTicks = ctx->passProbeEnabled ? ReadPassProbeTicks() : 0ull;
    {
        std::lock_guard<std::mutex> ctxLock(ctx->mutex);
        if (FAILED(ctx->RetainForPcDispatch(wrappedCmd, recordingLifetime))) {
            g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
            RecordTelemetryError(FFX_API_RETURN_ERROR_RUNTIME_ERROR, "reactive_context_lease");
            FlushAfterDispatch(true);
            return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
        }
        auto& opaqueScratch = ctx->packedColorInputs[0];
        const bool shareScratch = unpackOpaque && nativeOpaque.Get() == nativePre.Get();
        auto& preScratch = ctx->packedColorInputs[unpackOpaque && !shareScratch ? 1u : 0u];
        if ((unpackOpaque && FAILED(ctx->computePasses.UnpackInputLocked(
                 ctx->nativeDevice.Get(), ctx->tagUpscalerResource,
                 nativeCmdList.Get(), recordingLifetime, resourceScope,
                 nativeOpaque.Get(), opaqueDesc, FfxStateToD3D12State(opaqueState), true, opaqueScratch))) ||
            (unpackPre && !shareScratch && FAILED(ctx->computePasses.UnpackInputLocked(
                 ctx->nativeDevice.Get(), ctx->tagUpscalerResource,
                 nativeCmdList.Get(), recordingLifetime, resourceScope,
                 nativePre.Get(), preDesc, FfxStateToD3D12State(preState), true, preScratch)))) {
            g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
            RecordTelemetryError(FFX_API_RETURN_ERROR_RUNTIME_ERROR, "reactive_packed_hdr_unpack");
            FlushAfterDispatch(true);
            return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
        }
        std::array<pc_compat::ExternalPassResourceBinding, 3u> hostBindings{};
        UINT hostBindCount = 0u;
        if (!unpackOpaque) {
            hostBindings[hostBindCount++] = {
                nativeOpaque.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                FfxStateToD3D12State(opaqueState), FALSE,
            };
        }
        if (!unpackPre) {
            hostBindings[hostBindCount++] = {
                nativePre.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                FfxStateToD3D12State(preState), FALSE,
            };
        }
        hostBindings[hostBindCount++] = {
            nativeOut.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            FfxStateToD3D12State(outState), TRUE,
        };
        bool usingHostScope = false;
        bool scopeBeginFailed = false;
        if (resourceScope) {
            const HRESULT beginHr = resourceScope->BeginExternalPassResources(
                hostBindCount, hostBindings.data());
            if (SUCCEEDED(beginHr)) {
                usingHostScope = true;
            } else {
                scopeBeginFailed = true;
                rc = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                failStage = "reactive_scope_begin";
                TracePrintf("[pc_compat][ffx_xbox] reactive BeginExternalPassResources failed hr=0x%08X.\n",
                            static_cast<unsigned>(beginHr));
            }
        }

        if (!scopeBeginFailed) {
            ScopedFfxResourceStates stateGuard;
            if (usingHostScope) {
                effOpaqueState = FFX_API_RESOURCE_STATE_COMPUTE_READ;
                effPreState = FFX_API_RESOURCE_STATE_COMPUTE_READ;
                effOutState = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
            } else {
                effOpaqueState = unpackOpaque ? FFX_API_RESOURCE_STATE_COMPUTE_READ
                    : stateGuard.PrepareInput(nativeOpaque.Get(), opaqueState);
                effPreState = unpackPre ? FFX_API_RESOURCE_STATE_COMPUTE_READ
                    : stateGuard.PrepareInput(nativePre.Get(), preState);
                effOutState = stateGuard.PrepareUavOutput(nativeOut.Get(), outState, true);
            }

            ffxDispatchDescUpscaleGenerateReactiveMask pcDesc = *src;
            pcDesc.header.pNext = nullptr;
            pcDesc.commandList = nativeCmdList.Get();
            pcDesc.colorOpaqueOnly = BuildRefreshedFfxResourceFromDesc(
                unpackOpaque ? opaqueScratch.texture.Get() : nativeOpaque.Get(),
                unpackOpaque ? opaqueScratch.desc : opaqueDesc, effOpaqueState,
                false, false, src->colorOpaqueOnly.description.format);
            pcDesc.colorPreUpscale = BuildRefreshedFfxResourceFromDesc(
                unpackPre ? preScratch.texture.Get() : nativePre.Get(),
                unpackPre ? preScratch.desc : preDesc, effPreState,
                false, false, src->colorPreUpscale.description.format);
            pcDesc.outReactive = BuildRefreshedFfxResourceFromDesc(
                nativeOut.Get(), outDesc, effOutState, false, true, src->outReactive.description.format);

            if (!usingHostScope) {
                stateGuard.Enter(nativeCmdList.Get());
            }
            rc = ctx->runtime->ffx.Dispatch(&ctx->pcContext, &pcDesc.header);
            if (usingHostScope) {
                const HRESULT endHr = resourceScope->EndExternalPassResources();
                if (FAILED(endHr)) {
                    TracePrintf("[pc_compat][ffx_xbox] reactive EndExternalPassResources failed hr=0x%08X.\n",
                                static_cast<unsigned>(endHr));
                    if (rc == FFX_API_RETURN_OK) {
                        rc = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                        failStage = "reactive_scope_restore";
                    }
                }
            } else {
                if (rc == FFX_API_RETURN_OK) {
                    stateGuard.EmitTrailingUavIfNeeded(nativeCmdList.Get());
                }
                stateGuard.Exit();
            }
        }
    }
    if (ctx->passProbeEnabled) {
        const uint64_t seq = ctx->passProbeSeq.fetch_add(1u, std::memory_order_relaxed) + 1u;
        const double recUs = PassProbeElapsedUs(probeStartTicks);
        char line[512]{};
        std::snprintf(
            line, sizeof(line),
            "seq=%llu kind=reactive rc=%u render=%ux%u force_common=%u "
            "src_states=0x%X/0x%X/0x%X eff_states=0x%X/0x%X/0x%X "
            "ptrs=%p/%p/%p rec_us=%.1f\n",
            static_cast<unsigned long long>(seq),
            static_cast<unsigned>(rc),
            src->renderSize.width,
            src->renderSize.height,
            forceCommon ? 1u : 0u,
            opaqueState, preState, outState,
            effOpaqueState, effPreState, effOutState,
            static_cast<const void*>(nativeOpaque.Get()),
            static_cast<const void*>(nativePre.Get()),
            static_cast<const void*>(nativeOut.Get()),
            recUs);
        AppendPassProbeLogLine(ctx->passProbeLogPath, line);
    }
    if (rc == FFX_API_RETURN_OK) {
        g_telemetry.dispatchReactiveOk.fetch_add(1u, std::memory_order_relaxed);
        if (notifier && nativeOut) {
            notifier->OnExternalUpscaleOutput(nativePre.Get(), nativeOut.Get(), outDesc.Format, 0u, 0u, nullptr);
        }
    } else {
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(rc, failStage);
    }
    FlushAfterDispatch(rc != FFX_API_RETURN_OK);
    return rc;
}

} // namespace

ffxReturnCode_t ShimFfxDispatch(
    ffxContext* context,
    const ffxDispatchDescHeader* desc) noexcept
{
    ShimUpscaleContext* ctx = UnwrapShimContext(context);
    if (!ctx || !desc) {
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "dispatch_param");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    if (desc->type == FFX_API_DISPATCH_DESC_TYPE_UPSCALE_GENERATEREACTIVEMASK) {
        return DispatchGenerateReactiveMask(
            ctx, reinterpret_cast<const ffxDispatchDescUpscaleGenerateReactiveMask*>(desc));
    }

    if (desc->type != FFX_API_DISPATCH_DESC_TYPE_UPSCALE) {
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE, "dispatch_unknown_desc");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }

    const auto* src = reinterpret_cast<const ffxDispatchDescUpscale*>(desc);

    ScarlettExternalPassBindings pass;
    if (!TryQueryScarlettExternalPassContext(src->commandList, pass)) {
        TracePrintf("[pc_compat][ffx_xbox] ffxDispatch failed to unwrap commandList=%p\n", src->commandList);
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "dispatch_unwrap_cmd");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
    const bool wrappedCmd = pass.context != nullptr;
    if (wrappedCmd) {
        g_telemetry.unwrappedCmdLists.fetch_add(1u, std::memory_order_relaxed);
    }

    const auto& nativeCmdList = pass.native;
    auto* const notifier = pass.notifier;
    auto* const resourceScope = pass.resourceScope;
    auto* const recordingLifetime = pass.recordingLifetime;
    pc_compat::ScopedExternalNativeComputePass passScope(notifier);
    const bool forceCommon = (notifier && notifier->UsesCommonRestingResourceState() != FALSE);

    auto unwrap = [](const FfxApiResource& r, ComPtr<ID3D12Resource>& out) noexcept {
        bool wrapped = false;
        if (!pc_compat::UnwrapScarlettNativeResource(r.resource, out, &wrapped)) return false;
        if (wrapped) {
            g_telemetry.unwrappedResources.fetch_add(1u, std::memory_order_relaxed);
        }
        return true;
    };

    ComPtr<ID3D12Resource> nativeColor;
    ComPtr<ID3D12Resource> nativeOutput;
    if (!unwrap(src->color, nativeColor) || !unwrap(src->output, nativeOutput)) {
        TracePrintf("[pc_compat][ffx_xbox] ffxDispatch missing required color (%p) or output (%p)\n",
                    src->color.resource, src->output.resource);
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "dispatch_unwrap_res");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    ComPtr<ID3D12Resource> nativeDepth;
    ComPtr<ID3D12Resource> nativeMv;
    ComPtr<ID3D12Resource> nativeExposure;
    ComPtr<ID3D12Resource> nativeReactive;
    ComPtr<ID3D12Resource> nativeTc;
    const auto unwrapOptional = [&](const FfxApiResource& r, ComPtr<ID3D12Resource>& out) noexcept {
        return !r.resource || unwrap(r, out);
    };
    if (!unwrapOptional(src->depth, nativeDepth) || !unwrapOptional(src->motionVectors, nativeMv) ||
        !unwrapOptional(src->exposure, nativeExposure) || !unwrapOptional(src->reactive, nativeReactive) ||
        !unwrapOptional(src->transparencyAndComposition, nativeTc)) {
        // Absence is legal. A supplied guest resource that failed to unwrap
        // must never survive in the descriptor copied to the desktop SDK.
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "dispatch_unwrap_optional_res");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    const D3D12_RESOURCE_DESC colorDesc = nativeColor->GetDesc();
    const D3D12_RESOURCE_DESC outputDesc = nativeOutput->GetDesc();
    const D3D12_RESOURCE_DESC depthDesc = nativeDepth ? nativeDepth->GetDesc() : D3D12_RESOURCE_DESC{};
    const D3D12_RESOURCE_DESC mvDesc = nativeMv ? nativeMv->GetDesc() : D3D12_RESOURCE_DESC{};

    const uint32_t maxColorW = std::min(static_cast<uint32_t>(colorDesc.Width), ctx->maxRenderWidth);
    const uint32_t maxColorH = std::min(colorDesc.Height, ctx->maxRenderHeight);
    const uint32_t maxOutW = std::min(static_cast<uint32_t>(outputDesc.Width), ctx->maxUpscaleWidth);
    const uint32_t maxOutH = std::min(outputDesc.Height, ctx->maxUpscaleHeight);

    uint32_t renderW = src->renderSize.width > 0u
        ? std::min(src->renderSize.width, maxColorW)
        : maxColorW;
    uint32_t renderH = src->renderSize.height > 0u
        ? std::min(src->renderSize.height, maxColorH)
        : maxColorH;
    uint32_t liveOverrideW = 0u;
    uint32_t liveOverrideH = 0u;
    if (TryGetLiveOverrideRenderDimensions(liveOverrideW, liveOverrideH)) {
        renderW = std::min(liveOverrideW, maxColorW);
        renderH = std::min(liveOverrideH, maxColorH);
    }
    const uint32_t upscaleW = src->upscaleSize.width > 0u
        ? std::min(src->upscaleSize.width, maxOutW)
        : maxOutW;
    const uint32_t upscaleH = src->upscaleSize.height > 0u
        ? std::min(src->upscaleSize.height, maxOutH)
        : maxOutH;

    if (renderW == 0u || renderH == 0u || upscaleW == 0u || upscaleH == 0u) {
        g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
        RecordTelemetryError(FFX_API_RETURN_ERROR_PARAMETER, "dispatch_zero_size");
        FlushAfterDispatch(true);
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    g_telemetry.lastRenderW.store(renderW, std::memory_order_relaxed);
    g_telemetry.lastRenderH.store(renderH, std::memory_order_relaxed);
    g_telemetry.lastDisplayW.store(upscaleW, std::memory_order_relaxed);
    g_telemetry.lastDisplayH.store(upscaleH, std::memory_order_relaxed);
    g_telemetry.hasDepth.store(nativeDepth ? 1u : 0u, std::memory_order_relaxed);
    g_telemetry.hasMv.store(nativeMv ? 1u : 0u, std::memory_order_relaxed);
    g_telemetry.lastDepthFmt.store(
        nativeDepth ? static_cast<uint32_t>(depthDesc.Format) : 0u,
        std::memory_order_relaxed);
    g_telemetry.lastColorFmt.store(static_cast<uint32_t>(colorDesc.Format), std::memory_order_relaxed);
    g_telemetry.lastOutputFmt.store(static_cast<uint32_t>(outputDesc.Format), std::memory_order_relaxed);
    g_telemetry.lastMvFmt.store(
        nativeMv ? static_cast<uint32_t>(mvDesc.Format) : 0u,
        std::memory_order_relaxed);
    g_telemetry.lastColorResW.store(static_cast<uint32_t>(colorDesc.Width), std::memory_order_relaxed);
    g_telemetry.lastColorResH.store(colorDesc.Height, std::memory_order_relaxed);
    g_telemetry.lastOutResW.store(static_cast<uint32_t>(outputDesc.Width), std::memory_order_relaxed);
    g_telemetry.lastOutResH.store(outputDesc.Height, std::memory_order_relaxed);
    g_telemetry.lastDepthResW.store(nativeDepth ? static_cast<uint32_t>(depthDesc.Width) : 0u, std::memory_order_relaxed);
    g_telemetry.lastDepthResH.store(nativeDepth ? depthDesc.Height : 0u, std::memory_order_relaxed);
    g_telemetry.lastMvResW.store(nativeMv ? static_cast<uint32_t>(mvDesc.Width) : 0u, std::memory_order_relaxed);
    g_telemetry.lastMvResH.store(nativeMv ? mvDesc.Height : 0u, std::memory_order_relaxed);
    g_telemetry.lastForceCommon.store(forceCommon ? 1u : 0u, std::memory_order_relaxed);
    g_telemetry.lastSrcColorState.store(src->color.state, std::memory_order_relaxed);
    g_telemetry.lastSrcDepthState.store(src->depth.state, std::memory_order_relaxed);
    g_telemetry.lastSrcMvState.store(src->motionVectors.state, std::memory_order_relaxed);
    g_telemetry.lastSrcOutState.store(src->output.state, std::memory_order_relaxed);
    g_telemetry.hasExposure.store(nativeExposure ? 1u : 0u, std::memory_order_relaxed);
    g_telemetry.hasReactive.store(nativeReactive ? 1u : 0u, std::memory_order_relaxed);
    g_telemetry.hasTc.store(nativeTc ? 1u : 0u, std::memory_order_relaxed);
    g_telemetry.lastDispatchFlags.store(
        src->flags & kFfxApiUpscaleDispatchFlagsPcMask,
        std::memory_order_relaxed);

    auto resolveFfxState = [forceCommon](uint32_t callerState, uint32_t defaultState) noexcept -> uint32_t {
        if (forceCommon) {
            return FFX_API_RESOURCE_STATE_COMMON;
        }
        return callerState != 0u ? callerState : defaultState;
    };

    const uint32_t colorFfxState = resolveFfxState(src->color.state, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t depthFfxState = resolveFfxState(src->depth.state, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t mvFfxState = resolveFfxState(src->motionVectors.state, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t exposureFfxState = resolveFfxState(src->exposure.state, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t reactiveFfxState = resolveFfxState(src->reactive.state, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t tcFfxState = resolveFfxState(src->transparencyAndComposition.state, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t outputFfxState = resolveFfxState(src->output.state, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);

    const bool outputSupportsUav =
        ((outputDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) &&
        !IsSrgbFormat(outputDesc.Format) &&
        (outputDesc.SampleDesc.Count <= 1u) &&
        (nativeOutput.Get() != nativeColor.Get());

    bool dispatchSucceeded = false;
    bool usedPcSdk = false;
    bool usingScratchOutput = false;
    bool bypassUsed = false;
    ffxReturnCode_t dispatchErr = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    const char* dispatchFailStage = "dispatch_fallback";
    const uint64_t probeStartTicks = ctx->passProbeEnabled ? ReadPassProbeTicks() : 0ull;
    uint32_t probeEffColorState = colorFfxState;
    uint32_t probeEffDepthState = depthFfxState;
    uint32_t probeEffMvState = mvFfxState;
    uint32_t probeEffOutState = outputFfxState;
    bool probeResetUsed = src->reset;
    float probePreExp = src->preExposure;
    float probeDtMs = src->frameTimeDelta;
    float probeNear = src->cameraNear;
    float probeFar = src->cameraFar;
    float probeJitterX = src->jitterOffset.x;
    float probeJitterY = src->jitterOffset.y;
    float probeMvScaleX = src->motionVectorScale.x;
    float probeMvScaleY = src->motionVectorScale.y;
    const bool unpackColor = NeedsPackedHdrUnpack(colorDesc.Format, src->color);
    {
        std::lock_guard<std::mutex> ctxLock(ctx->mutex);
        ID3D12Resource* dispatchColor = nativeColor.Get();
        const D3D12_RESOURCE_DESC* colorDispatchDesc = &colorDesc;
        if (unpackColor) {
            auto& converted = ctx->packedColorInputs[0];
            if ((wrappedCmd && !recordingLifetime) ||
                FAILED(ctx->computePasses.UnpackInputLocked(
                    ctx->nativeDevice.Get(), ctx->tagUpscalerResource,
                    nativeCmdList.Get(), recordingLifetime, resourceScope,
                    nativeColor.Get(), colorDesc, FfxStateToD3D12State(colorFfxState), true, converted))) {
                g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
                RecordTelemetryError(FFX_API_RETURN_ERROR_RUNTIME_ERROR, "dispatch_packed_hdr_unpack");
                FlushAfterDispatch(true);
                return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
            }
            dispatchColor = converted.texture.Get();
            colorDispatchDesc = &converted.desc;
        }
        const D3D12_RESOURCE_STATES dispatchColorState = unpackColor
            ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : FfxStateToD3D12State(colorFfxState);

        ID3D12Resource* uavTarget = nativeOutput.Get();
        const D3D12_RESOURCE_DESC* uavTargetDesc = &outputDesc;
        uint32_t uavTargetFfxState = outputFfxState;
        if (!outputSupportsUav) {
            const DXGI_FORMAT scratchFmt = ResolveUavCompatibleFormat(outputDesc.Format);
            if (!EnsureUpscalerTexture(ctx->nativeDevice.Get(), ctx->tagUpscalerResource,
                    ctx->uavScratch, ctx->uavScratchDesc,
                    static_cast<uint32_t>(outputDesc.Width), outputDesc.Height, scratchFmt,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) {
                g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
                RecordTelemetryError(FFX_API_RETURN_ERROR_RUNTIME_ERROR, "dispatch_scratch");
                FlushAfterDispatch(true);
                return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
            }
            uavTarget = ctx->uavScratch.Get();
            uavTargetDesc = &ctx->uavScratchDesc;
            uavTargetFfxState = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
            usingScratchOutput = true;
        }

        auto finishScratchCopyIfNeeded = [&](HRESULT& outErrorHr, const char*& outFailStage) noexcept -> bool {
            outErrorHr = S_OK;
            outFailStage = nullptr;
            if (!usingScratchOutput) {
                return true;
            }
            const D3D12_RESOURCE_STATES outRestState = FfxStateToD3D12State(outputFfxState);
            if (resourceScope) {
                pc_compat::ExternalPassResourceBinding dstBind{
                    nativeOutput.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_COPY_DEST, outRestState, TRUE,
                };
                const HRESULT beginHr = resourceScope->BeginExternalPassResources(1u, &dstBind);
                if (FAILED(beginHr)) {
                    outErrorHr = beginHr;
                    outFailStage = "scratch_copy_scope_begin";
                    TracePrintf("[pc_compat][ffx_xbox] scratch copy BeginExternalPassResources failed hr=0x%08X.\n",
                                static_cast<unsigned>(beginHr));
                    return false;
                }
                D3D12_RESOURCE_BARRIER scratchBarrier{};
                scratchBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                scratchBarrier.Transition = {
                    uavTarget, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE,
                };
                nativeCmdList->ResourceBarrier(1u, &scratchBarrier);
                nativeCmdList->CopyResource(nativeOutput.Get(), uavTarget);
                std::swap(scratchBarrier.Transition.StateBefore, scratchBarrier.Transition.StateAfter);
                nativeCmdList->ResourceBarrier(1u, &scratchBarrier);
                const HRESULT endHr = resourceScope->EndExternalPassResources();
                if (FAILED(endHr)) {
                    outErrorHr = endHr;
                    outFailStage = "scratch_copy_scope_restore";
                    TracePrintf("[pc_compat][ffx_xbox] scratch copy EndExternalPassResources failed hr=0x%08X.\n",
                                static_cast<unsigned>(endHr));
                    return false;
                }
                g_telemetry.scratchOutputCopies.fetch_add(1u, std::memory_order_relaxed);
                return true;
            }
            std::array<D3D12_RESOURCE_BARRIER, 2> preCopy{};
            UINT preCount = 0u;
            preCopy[preCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            preCopy[preCount].Transition = {
                uavTarget, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE,
            };
            ++preCount;
            if (outRestState != D3D12_RESOURCE_STATE_COPY_DEST) {
                preCopy[preCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                preCopy[preCount].Transition = {
                    nativeOutput.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    outRestState, D3D12_RESOURCE_STATE_COPY_DEST,
                };
                ++preCount;
            }
            nativeCmdList->ResourceBarrier(preCount, preCopy.data());
            nativeCmdList->CopyResource(nativeOutput.Get(), uavTarget);
            for (UINT i = 0u; i < preCount; ++i) {
                std::swap(preCopy[i].Transition.StateBefore, preCopy[i].Transition.StateAfter);
            }
            nativeCmdList->ResourceBarrier(preCount, preCopy.data());
            g_telemetry.scratchOutputCopies.fetch_add(1u, std::memory_order_relaxed);
            return true;
        };

        const FsrRuntimeConfigSnapshot rtCfg = GetFsrRuntimeConfigSnapshot();
        const bool bypassRequested =
            (rtCfg.mode == FsrControlMode::Off || rtCfg.mode == FsrControlMode::Bypass);
        bypassUsed = bypassRequested;
        const bool runtimeForceFallback = rtCfg.forceFallback;
        const bool historyResetOverride = ConsumePendingHistoryReset();

        const float rawSharpness = (rtCfg.sharpnessOverride >= 0.0f)
            ? rtCfg.sharpnessOverride
            : src->sharpness;
        const float clampedSharpness = std::isfinite(rawSharpness)
            ? std::clamp(rawSharpness, 0.0f, 1.0f)
            : 0.0f;
        const bool enableSharpening =
            ((rtCfg.sharpnessOverride >= 0.0f) ? (clampedSharpness > 0.001f)
                                               : (src->enableSharpening && (clampedSharpness > 0.001f))) &&
            !bypassRequested;

        const bool fallbackAllowedForDispatch =
            runtimeForceFallback || ctx->fallbackMode || ctx->fallbackAllowed;
        bool scopeStateFailed = false;

        if (!bypassRequested && !runtimeForceFallback && !ctx->fallbackMode) {
            if (ctx->pcContext != nullptr &&
                ctx->runtime && ctx->runtime->IsReady() &&
                nativeDepth != nullptr && nativeMv != nullptr &&
                colorDesc.SampleDesc.Count <= 1u && depthDesc.SampleDesc.Count <= 1u) {

                std::array<pc_compat::ExternalPassResourceBinding, 8u> hostBindings{};
                UINT hostBindCount = 0u;
                auto addHostBinding = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES req, uint32_t ffxRest, bool isWrite) noexcept {
                    if (r && hostBindCount < hostBindings.size()) {
                        hostBindings[hostBindCount++] = {
                            r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            req, FfxStateToD3D12State(ffxRest), isWrite ? TRUE : FALSE,
                        };
                    }
                };
                const DXGI_FORMAT depthFormat = SanitizeScarlettDxgiFormat(depthDesc.Format);
                const bool unpackDepth = depthFormat == DXGI_FORMAT_R24G8_TYPELESS ||
                    depthFormat == DXGI_FORMAT_D24_UNORM_S8_UINT || depthFormat == DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                if (!unpackColor) {
                    addHostBinding(dispatchColor, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, colorFfxState, false);
                }
                if (!unpackDepth) {
                    addHostBinding(nativeDepth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, depthFfxState, false);
                }
                addHostBinding(nativeMv.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mvFfxState, false);
                addHostBinding(nativeExposure.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, exposureFfxState, false);
                addHostBinding(nativeReactive.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, reactiveFfxState, false);
                addHostBinding(nativeTc.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, tcFfxState, false);
                if (!usingScratchOutput) {
                    addHostBinding(uavTarget, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, uavTargetFfxState, true);
                }
                bool usingHostScope = false;
                const HRESULT retainHr = ctx->RetainForPcDispatch(
                    wrappedCmd, recordingLifetime, usingScratchOutput ? uavTarget : nullptr);
                if (FAILED(retainHr)) {
                    g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
                    RecordTelemetryError(FFX_API_RETURN_ERROR_RUNTIME_ERROR, "dispatch_pc_sdk_context_lease");
                    FlushAfterDispatch(true);
                    return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                }
                if (unpackDepth && FAILED(ctx->computePasses.UnpackInputLocked(
                        ctx->nativeDevice.Get(), ctx->tagUpscalerResource,
                        nativeCmdList.Get(), recordingLifetime, resourceScope,
                        nativeDepth.Get(), depthDesc, FfxStateToD3D12State(depthFfxState), false, ctx->depthInput))) {
                    g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
                    RecordTelemetryError(FFX_API_RETURN_ERROR_RUNTIME_ERROR, "dispatch_pc_sdk_depth_unpack");
                    FlushAfterDispatch(true);
                    return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                }
                if (resourceScope) {
                    const HRESULT beginHr = resourceScope->BeginExternalPassResources(hostBindCount, hostBindings.data());
                    if (SUCCEEDED(beginHr)) {
                        usingHostScope = true;
                    } else {
                        scopeStateFailed = true;
                        dispatchErr = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                        dispatchFailStage = "dispatch_pc_sdk_scope_begin";
                        TracePrintf("[pc_compat][ffx_xbox] PC ffxDispatch BeginExternalPassResources failed hr=0x%08X.\n",
                                    static_cast<unsigned>(beginHr));
                    }
                }

                if (!scopeStateFailed) {
                ScopedFfxResourceStates stateGuard;
                const uint32_t effColorState = usingHostScope || unpackColor
                    ? FFX_API_RESOURCE_STATE_COMPUTE_READ
                    : stateGuard.PrepareInput(dispatchColor, colorFfxState);
                const uint32_t effDepthState = usingHostScope || unpackDepth
                    ? FFX_API_RESOURCE_STATE_COMPUTE_READ
                    : stateGuard.PrepareInput(nativeDepth.Get(), depthFfxState);
                const uint32_t effMvState = usingHostScope
                    ? FFX_API_RESOURCE_STATE_COMPUTE_READ
                    : stateGuard.PrepareInput(nativeMv.Get(), mvFfxState);
                const uint32_t effExposureState = nativeExposure
                    ? (usingHostScope ? FFX_API_RESOURCE_STATE_COMPUTE_READ
                                      : stateGuard.PrepareInput(nativeExposure.Get(), exposureFfxState))
                    : exposureFfxState;
                const uint32_t effReactiveState = nativeReactive
                    ? (usingHostScope ? FFX_API_RESOURCE_STATE_COMPUTE_READ
                                      : stateGuard.PrepareInput(nativeReactive.Get(), reactiveFfxState))
                    : reactiveFfxState;
                const uint32_t effTcState = nativeTc
                    ? (usingHostScope ? FFX_API_RESOURCE_STATE_COMPUTE_READ
                                      : stateGuard.PrepareInput(nativeTc.Get(), tcFfxState))
                    : tcFfxState;
                const uint32_t effOutState = usingHostScope
                    ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS
                    : stateGuard.PrepareUavOutput(uavTarget, uavTargetFfxState, !usingScratchOutput);
                probeEffColorState = effColorState;
                probeEffDepthState = effDepthState;
                probeEffMvState = effMvState;
                probeEffOutState = effOutState;

                ffxDispatchDescUpscale pcDispatch{};
                pcDispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
                pcDispatch.header.pNext = nullptr;
                pcDispatch.commandList = nativeCmdList.Get();

                pcDispatch.color = BuildRefreshedFfxResourceFromDesc(
                    dispatchColor, *colorDispatchDesc, effColorState, false, false, src->color.description.format);
                pcDispatch.depth = BuildRefreshedFfxResourceFromDesc(
                    unpackDepth ? ctx->depthInput.texture.Get() : nativeDepth.Get(),
                    unpackDepth ? ctx->depthInput.desc : depthDesc, effDepthState,
                    true, false, src->depth.description.format);
                pcDispatch.motionVectors = BuildRefreshedFfxResourceFromDesc(
                    nativeMv.Get(), mvDesc, effMvState, false, false, src->motionVectors.description.format);
                pcDispatch.exposure = BuildRefreshedFfxResource(
                    nativeExposure.Get(), effExposureState, false, false, src->exposure.description.format);
                pcDispatch.reactive = BuildRefreshedFfxResource(
                    nativeReactive.Get(), effReactiveState, false, false, src->reactive.description.format);
                pcDispatch.transparencyAndComposition = BuildRefreshedFfxResource(
                    nativeTc.Get(), effTcState, false, false, src->transparencyAndComposition.description.format);
                pcDispatch.output = BuildRefreshedFfxResourceFromDesc(
                    uavTarget, *uavTargetDesc, effOutState, false, true, src->output.description.format);

                pcDispatch.jitterOffset.x = std::isfinite(src->jitterOffset.x) ? src->jitterOffset.x : 0.0f;
                pcDispatch.jitterOffset.y = std::isfinite(src->jitterOffset.y) ? src->jitterOffset.y : 0.0f;
                pcDispatch.motionVectorScale.x = std::isfinite(src->motionVectorScale.x) ? src->motionVectorScale.x : 1.0f;
                pcDispatch.motionVectorScale.y = std::isfinite(src->motionVectorScale.y) ? src->motionVectorScale.y : 1.0f;
                const uint32_t pcRenderW = (ctx->pcMaxRenderWidth > 0u)
                    ? std::min(renderW, std::min(ctx->pcMaxRenderWidth, upscaleW))
                    : std::min(renderW, upscaleW);
                const uint32_t pcRenderH = (ctx->pcMaxRenderHeight > 0u)
                    ? std::min(renderH, std::min(ctx->pcMaxRenderHeight, upscaleH))
                    : std::min(renderH, upscaleH);
                pcDispatch.renderSize = {std::max(1u, pcRenderW), std::max(1u, pcRenderH)};
                pcDispatch.upscaleSize = {upscaleW, upscaleH};
                pcDispatch.enableSharpening = enableSharpening;
                pcDispatch.sharpness = clampedSharpness;
                // Clamp frameTimeDelta to [0.1, 66.7] ms (>= 15 FPS real-time ceiling).
                // AMD FSR 3.1.4 takes milliseconds and decays temporal lock lifetimes and
                // auto-exposure smoothing by frameTimeDelta * 0.001 s; passing ~1000 ms on
                // slow frames expires temporal locks every frame and snaps auto-exposure,
                // while <= 66.7 ms is a no-op at >= 15 FPS.
                constexpr float kMaxRealTimeFrameTimeDeltaMs = 66.7f;
                pcDispatch.frameTimeDelta = (std::isfinite(src->frameTimeDelta) && src->frameTimeDelta > 0.0f)
                    ? std::clamp(src->frameTimeDelta, 0.1f, kMaxRealTimeFrameTimeDeltaMs)
                    : 16.6667f;
                pcDispatch.preExposure = (std::isfinite(src->preExposure) && src->preExposure > 1e-4f)
                    ? src->preExposure
                    : 1.0f;
                const bool autoFirstOrResizeReset =
                    !ctx->hasDispatchedPcSdk ||
                    ctx->lastDispatchedRenderW != pcDispatch.renderSize.width ||
                    ctx->lastDispatchedRenderH != pcDispatch.renderSize.height ||
                    ctx->lastDispatchedUpscaleW != pcDispatch.upscaleSize.width ||
                    ctx->lastDispatchedUpscaleH != pcDispatch.upscaleSize.height;
                pcDispatch.reset = src->reset || historyResetOverride || autoFirstOrResizeReset;
                auto sanitizePlane = [](float val, float fallback) noexcept -> float {
                    if (std::isfinite(val) && val > 0.0f) {
                        return val;
                    }
                    if (std::isinf(val) && val > 0.0f) {
                        return FLT_MAX;
                    }
                    return fallback;
                };
                const bool depthInverted = (ctx->createFlags & FFX_UPSCALE_ENABLE_DEPTH_INVERTED) != 0u;
                const bool depthInfinite = (ctx->createFlags & FFX_UPSCALE_ENABLE_DEPTH_INFINITE) != 0u;
                const float defaultNear = depthInverted ? (depthInfinite ? FLT_MAX : 10000.0f) : 0.1f;
                const float defaultFar = depthInverted ? 0.1f : (depthInfinite ? FLT_MAX : 10000.0f);
                pcDispatch.cameraNear = sanitizePlane(src->cameraNear, defaultNear);
                pcDispatch.cameraFar = sanitizePlane(src->cameraFar, defaultFar);
                if (!depthInfinite && std::fabs(pcDispatch.cameraNear - pcDispatch.cameraFar) < 1e-5f) {
                    pcDispatch.cameraNear = defaultNear;
                    pcDispatch.cameraFar = defaultFar;
                }
                pcDispatch.cameraFovAngleVertical =
                    (std::isfinite(src->cameraFovAngleVertical) && src->cameraFovAngleVertical > 0.01f)
                        ? std::clamp(src->cameraFovAngleVertical, 0.05f, 3.05f)
                        : 1.0471976f;
                pcDispatch.viewSpaceToMetersFactor =
                    (std::isfinite(src->viewSpaceToMetersFactor) && src->viewSpaceToMetersFactor > 0.0f)
                        ? src->viewSpaceToMetersFactor
                        : 1.0f;
                pcDispatch.flags = src->flags & kFfxApiUpscaleDispatchFlagsPcMask;

                g_telemetry.lastResetFlag.store(pcDispatch.reset ? 1u : 0u, std::memory_order_relaxed);
                if (pcDispatch.reset) {
                    g_telemetry.resetCount.fetch_add(1u, std::memory_order_relaxed);
                }
                g_telemetry.lastPreExposureBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.preExposure), std::memory_order_relaxed);
                g_telemetry.lastCameraNearBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.cameraNear), std::memory_order_relaxed);
                g_telemetry.lastCameraFarBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.cameraFar), std::memory_order_relaxed);
                g_telemetry.lastMvScaleXBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.motionVectorScale.x), std::memory_order_relaxed);
                g_telemetry.lastMvScaleYBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.motionVectorScale.y), std::memory_order_relaxed);
                g_telemetry.lastJitterXBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.jitterOffset.x), std::memory_order_relaxed);
                g_telemetry.lastJitterYBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.jitterOffset.y), std::memory_order_relaxed);
                g_telemetry.lastFrameTimeDeltaBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.frameTimeDelta), std::memory_order_relaxed);
                g_telemetry.lastCameraFovBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.cameraFovAngleVertical), std::memory_order_relaxed);
                g_telemetry.lastEnableSharpening.store(
                    pcDispatch.enableSharpening ? 1u : 0u, std::memory_order_relaxed);
                g_telemetry.lastSharpnessBits.store(
                    std::bit_cast<uint32_t>(pcDispatch.sharpness), std::memory_order_relaxed);

                probeResetUsed = pcDispatch.reset;
                probePreExp = pcDispatch.preExposure;
                probeDtMs = pcDispatch.frameTimeDelta;
                probeNear = pcDispatch.cameraNear;
                probeFar = pcDispatch.cameraFar;
                probeJitterX = pcDispatch.jitterOffset.x;
                probeJitterY = pcDispatch.jitterOffset.y;
                probeMvScaleX = pcDispatch.motionVectorScale.x;
                probeMvScaleY = pcDispatch.motionVectorScale.y;

                if (!usingHostScope) {
                    stateGuard.Enter(nativeCmdList.Get());
                }
                const ffxReturnCode_t rc = ctx->runtime->ffx.Dispatch(&ctx->pcContext, &pcDispatch.header);
                if (rc == FFX_API_RETURN_OK) {
                    // When using scratch output, finishScratchCopyIfNeeded immediately emits a
                    // UAV -> COPY_SOURCE transition barrier which already synchronizes UAV writes.
                    // When direct UAV output is active, EndExternalPassResources / stateGuard.Exit
                    // restores exact host state and guarantees trailing UAV visibility.
                    HRESULT restoreHr = S_OK;
                    const char* restoreStage = nullptr;
                    if (usingHostScope) {
                        restoreHr = resourceScope->EndExternalPassResources();
                        if (FAILED(restoreHr)) {
                            restoreStage = "dispatch_pc_sdk_scope_restore";
                        }
                    } else {
                        stateGuard.EmitTrailingUavIfNeeded(nativeCmdList.Get());
                        stateGuard.Exit();
                    }
                    if (SUCCEEDED(restoreHr)) {
                        static_cast<void>(finishScratchCopyIfNeeded(restoreHr, restoreStage));
                    }
                    if (SUCCEEDED(restoreHr)) {
                        ctx->hasDispatchedPcSdk = true;
                        ctx->lastDispatchedRenderW = pcDispatch.renderSize.width;
                        ctx->lastDispatchedRenderH = pcDispatch.renderSize.height;
                        ctx->lastDispatchedUpscaleW = pcDispatch.upscaleSize.width;
                        ctx->lastDispatchedUpscaleH = pcDispatch.upscaleSize.height;
                        dispatchSucceeded = true;
                        usedPcSdk = true;
                    } else {
                        scopeStateFailed = true;
                        dispatchErr = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                        dispatchFailStage = restoreStage ? restoreStage : "dispatch_pc_sdk_scope_restore";
                        TracePrintf("[pc_compat][ffx_xbox] PC ffxDispatch state restore failed (%s hr=0x%08X).\n",
                                    dispatchFailStage, static_cast<unsigned>(restoreHr));
                    }
                } else {
                    if (usingHostScope) {
                        const HRESULT endHr = resourceScope->EndExternalPassResources();
                        if (FAILED(endHr)) {
                            scopeStateFailed = true;
                            TracePrintf("[pc_compat][ffx_xbox] PC ffxDispatch error-path EndExternalPassResources failed hr=0x%08X.\n",
                                        static_cast<unsigned>(endHr));
                        }
                    } else {
                        stateGuard.Exit();
                    }
                    dispatchErr = rc;
                    dispatchFailStage = "dispatch_pc_sdk";
                    RecordTelemetryError(rc, "dispatch_pc_sdk");
                    TracePrintf("[pc_compat][ffx_xbox] PC ffxDispatch failed rc=%u%s.\n",
                                static_cast<unsigned>(rc),
                                (fallbackAllowedForDispatch && !scopeStateFailed)
                                    ? "; falling back (test/WARP mode)"
                                    : "; fallback disabled");
                }
                } // if (!scopeStateFailed)
            } else if (!fallbackAllowedForDispatch) {
                if (ctx->pcContext == nullptr || !ctx->runtime || !ctx->runtime->IsReady()) {
                    dispatchErr = FFX_API_RETURN_NO_PROVIDER;
                    dispatchFailStage = "dispatch_no_pc_sdk";
                } else {
                    dispatchErr = FFX_API_RETURN_ERROR_PARAMETER;
                    dispatchFailStage = "dispatch_missing_inputs";
                }
                TracePrintf(
                    "[pc_compat][ffx_xbox] PC ffxDispatch rejected on HW GPU (%s; depth=%d mv=%d msaa=%u/%u); fallback disabled in production.\n",
                    dispatchFailStage,
                    nativeDepth ? 1 : 0,
                    nativeMv ? 1 : 0,
                    static_cast<unsigned>(colorDesc.SampleDesc.Count),
                    static_cast<unsigned>(depthDesc.SampleDesc.Count));
            }
        }

        if (!dispatchSucceeded && !scopeStateFailed && (bypassRequested || fallbackAllowedForDispatch)) {
            // Explicit bypass mode (UpscalerMode=Off/Bypass) or gated fallback (forceFallback / WARP / unsupported GPU)
            const D3D12_RESOURCE_STATES colorRest = dispatchColorState;
            const D3D12_RESOURCE_STATES uavRest = FfxStateToD3D12State(uavTargetFfxState);
            std::array<pc_compat::ExternalPassResourceBinding, 2u> fbBindings{};
            UINT fbBindCount = 0u;
            if (!unpackColor) {
                fbBindings[fbBindCount++] = {
                    dispatchColor, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, colorRest, FALSE,
                };
            }
            if (!usingScratchOutput) {
                fbBindings[fbBindCount++] = {
                    uavTarget, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, uavRest, TRUE,
                };
            }
            bool fbHostScoped = false;
            if (resourceScope) {
                const HRESULT fbBeginHr = resourceScope->BeginExternalPassResources(fbBindCount, fbBindings.data());
                if (SUCCEEDED(fbBeginHr)) {
                    fbHostScoped = true;
                } else {
                    scopeStateFailed = true;
                    dispatchErr = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                    dispatchFailStage = "dispatch_fallback_scope_begin";
                    TracePrintf("[pc_compat][ffx_xbox] fallback BeginExternalPassResources failed hr=0x%08X.\n",
                                static_cast<unsigned>(fbBeginHr));
                }
            }
            HRESULT fbHr = E_FAIL;
            if (!scopeStateFailed) {
                const D3D12_RESOURCE_STATES fbColorState = fbHostScoped
                    ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                    : colorRest;
                const D3D12_RESOURCE_STATES fbUavState = fbHostScoped
                    ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                    : uavRest;
                const bool emitTrailingUavBarrier =
                    !fbHostScoped && !usingScratchOutput && (uavRest == D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                fbHr = ctx->computePasses.RecordFallbackUpscaleLocked(
                    ctx->nativeDevice.Get(),
                    nativeCmdList.Get(),
                    recordingLifetime,
                    dispatchColor,
                    *colorDispatchDesc,
                    ResolveSrvCompatibleFormat(colorDispatchDesc->Format),
                    fbColorState,
                    uavTarget,
                    *uavTargetDesc,
                    fbUavState,
                    nativeOutput.Get(),
                    renderW,
                    renderH,
                    upscaleW,
                    upscaleH,
                    enableSharpening,
                    clampedSharpness,
                    emitTrailingUavBarrier);
                if (fbHostScoped) {
                    const HRESULT fbEndHr = resourceScope->EndExternalPassResources();
                    if (FAILED(fbEndHr)) {
                        scopeStateFailed = true;
                        dispatchErr = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                        dispatchFailStage = "dispatch_fallback_scope_restore";
                        TracePrintf("[pc_compat][ffx_xbox] fallback EndExternalPassResources failed hr=0x%08X.\n",
                                    static_cast<unsigned>(fbEndHr));
                    }
                }
            }
            if (!scopeStateFailed && SUCCEEDED(fbHr)) {
                HRESULT scratchHr = S_OK;
                const char* scratchStage = nullptr;
                if (finishScratchCopyIfNeeded(scratchHr, scratchStage)) {
                    dispatchSucceeded = true;
                } else {
                    scopeStateFailed = true;
                    dispatchErr = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                    dispatchFailStage = scratchStage ? scratchStage : "scratch_copy_scope_restore";
                }
            } else if (!scopeStateFailed && fbHr != E_NOTIMPL) {
                dispatchErr = fbHr == E_OUTOFMEMORY
                    ? FFX_API_RETURN_ERROR_MEMORY
                    : FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                dispatchFailStage = "dispatch_fallback_binding";
                TracePrintf("[pc_compat][ffx_xbox] fallback descriptor binding failed hr=0x%08X.\n",
                            static_cast<unsigned>(fbHr));
            } else if (!scopeStateFailed && !unpackColor && colorDesc.Format == outputDesc.Format) {
                // Last-resort safe copy fallback if shader compiler is unavailable
                const D3D12_RESOURCE_STATES outRest = FfxStateToD3D12State(outputFfxState);
                std::array<pc_compat::ExternalPassResourceBinding, 2u> copyBindings{
                    pc_compat::ExternalPassResourceBinding{
                        nativeColor.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COPY_SOURCE, colorRest, FALSE,
                    },
                    pc_compat::ExternalPassResourceBinding{
                        nativeOutput.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COPY_DEST, outRest, TRUE,
                    },
                };
                bool copyHostScoped = false;
                if (resourceScope && (nativeColor.Get() != nativeOutput.Get())) {
                    const HRESULT copyBeginHr = resourceScope->BeginExternalPassResources(2u, copyBindings.data());
                    if (SUCCEEDED(copyBeginHr)) {
                        copyHostScoped = true;
                    } else {
                        scopeStateFailed = true;
                        dispatchErr = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                        dispatchFailStage = "dispatch_copy_scope_begin";
                        TracePrintf("[pc_compat][ffx_xbox] copy fallback BeginExternalPassResources failed hr=0x%08X.\n",
                                    static_cast<unsigned>(copyBeginHr));
                    }
                }
                if (!scopeStateFailed) {
                    std::array<D3D12_RESOURCE_BARRIER, 2> barriers{};
                    UINT bCount = 0u;
                    if (!copyHostScoped) {
                        if (colorRest != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                            barriers[bCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            barriers[bCount].Transition = {
                                nativeColor.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                colorRest, D3D12_RESOURCE_STATE_COPY_SOURCE,
                            };
                            ++bCount;
                        }
                        if (outRest != D3D12_RESOURCE_STATE_COPY_DEST) {
                            barriers[bCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            barriers[bCount].Transition = {
                                nativeOutput.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                outRest, D3D12_RESOURCE_STATE_COPY_DEST,
                            };
                            ++bCount;
                        }
                        if (bCount > 0u) {
                            nativeCmdList->ResourceBarrier(bCount, barriers.data());
                        }
                    }
                    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
                    dstLoc.pResource = nativeOutput.Get();
                    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
                    srcLoc.pResource = nativeColor.Get();
                    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    D3D12_BOX box{0u, 0u, 0u, std::min(renderW, upscaleW), std::min(renderH, upscaleH), 1u};
                    nativeCmdList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, &box);
                    if (copyHostScoped) {
                        const HRESULT copyEndHr = resourceScope->EndExternalPassResources();
                        if (FAILED(copyEndHr)) {
                            scopeStateFailed = true;
                            dispatchErr = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
                            dispatchFailStage = "dispatch_copy_scope_restore";
                            TracePrintf("[pc_compat][ffx_xbox] copy fallback EndExternalPassResources failed hr=0x%08X.\n",
                                        static_cast<unsigned>(copyEndHr));
                        }
                    } else if (bCount > 0u) {
                        for (UINT i = 0u; i < bCount; ++i) {
                            std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
                        }
                        nativeCmdList->ResourceBarrier(bCount, barriers.data());
                    }
                    if (!scopeStateFailed) {
                        usingScratchOutput = false;
                        dispatchSucceeded = true;
                    }
                }
            }
        }
    }

    if (ctx->passProbeEnabled) {
        const uint64_t seq = ctx->passProbeSeq.fetch_add(1u, std::memory_order_relaxed) + 1u;
        const double recUs = PassProbeElapsedUs(probeStartTicks);
        const char* modeLabel = dispatchSucceeded
            ? (usedPcSdk ? "pc_sdk" : (bypassUsed ? "bypass" : "fallback"))
            : "fail";
        const D3D12_RESOURCE_DESC expDesc = nativeExposure ? nativeExposure->GetDesc() : D3D12_RESOURCE_DESC{};
        const D3D12_RESOURCE_DESC reactDesc = nativeReactive ? nativeReactive->GetDesc() : D3D12_RESOURCE_DESC{};
        char line[1024]{};
        std::snprintf(
            line, sizeof(line),
            "seq=%llu kind=upscale mode=%s rc=%u render=%ux%u display=%ux%u "
            "cflags=0x%X dflags=0x%X reset=%u pre_exp=%.4f dt_ms=%.2f near=%.3f far=%.3f "
            "jitter=%.4f,%.4f mv_scale=%.2fx%.2f force_common=%u scratch=%u "
            "fmts=%u/%u/%u/%u/%u/%u src_states=0x%X/0x%X/0x%X/0x%X eff_states=0x%X/0x%X/0x%X/0x%X "
            "has_exp=%u has_react=%u has_tc=%u ptrs=%p/%p/%p/%p/%p rec_us=%.1f\n",
            static_cast<unsigned long long>(seq),
            modeLabel,
            static_cast<unsigned>(dispatchSucceeded ? FFX_API_RETURN_OK : dispatchErr),
            renderW, renderH, upscaleW, upscaleH,
            ctx->createFlags,
            src->flags & kFfxApiUpscaleDispatchFlagsPcMask,
            probeResetUsed ? 1u : 0u,
            static_cast<double>(probePreExp),
            static_cast<double>(probeDtMs),
            static_cast<double>(probeNear),
            static_cast<double>(probeFar),
            static_cast<double>(probeJitterX),
            static_cast<double>(probeJitterY),
            static_cast<double>(probeMvScaleX),
            static_cast<double>(probeMvScaleY),
            forceCommon ? 1u : 0u,
            usingScratchOutput ? 1u : 0u,
            static_cast<unsigned>(colorDesc.Format),
            static_cast<unsigned>(depthDesc.Format),
            static_cast<unsigned>(mvDesc.Format),
            static_cast<unsigned>(expDesc.Format),
            static_cast<unsigned>(reactDesc.Format),
            static_cast<unsigned>(outputDesc.Format),
            colorFfxState, depthFfxState, mvFfxState, outputFfxState,
            probeEffColorState, probeEffDepthState, probeEffMvState, probeEffOutState,
            nativeExposure ? 1u : 0u,
            nativeReactive ? 1u : 0u,
            nativeTc ? 1u : 0u,
            static_cast<const void*>(nativeColor.Get()),
            static_cast<const void*>(nativeDepth.Get()),
            static_cast<const void*>(nativeMv.Get()),
            static_cast<const void*>(nativeExposure.Get()),
            static_cast<const void*>(nativeOutput.Get()),
            recUs);
        AppendPassProbeLogLine(ctx->passProbeLogPath, line);
    }

    if (dispatchSucceeded) {
        bool forceFlush = false;
        g_telemetry.usedScratchCopy.store(usingScratchOutput ? 1u : 0u, std::memory_order_relaxed);
        if (usedPcSdk) {
            g_telemetry.dispatchSdkOk.fetch_add(1u, std::memory_order_relaxed);
        } else if (bypassUsed) {
            const uint64_t prev = g_telemetry.dispatchBypassOk.fetch_add(1u, std::memory_order_relaxed);
            forceFlush = (prev == 0u);
        } else {
            const uint64_t prev = g_telemetry.dispatchFallbackOk.fetch_add(1u, std::memory_order_relaxed);
            forceFlush = (prev == 0u);
        }
        if (notifier) {
            notifier->OnExternalUpscaleOutput(
                nativeColor.Get(),
                nativeOutput.Get(),
                outputDesc.Format,
                upscaleW,
                upscaleH,
                nullptr);
        }
        FlushAfterDispatch(forceFlush);
        return FFX_API_RETURN_OK;
    }

    g_telemetry.dispatchFail.fetch_add(1u, std::memory_order_relaxed);
    RecordTelemetryError(dispatchErr, dispatchFailStage);
    FlushAfterDispatch(true);
    return dispatchErr;
}

void OnProcessAttach() noexcept
{
    InitializeFsrControlConfig();
    g_telemetry.attached.store(1u, std::memory_order_relaxed);
    WriteAttachTelemetryOnce();
}

} // namespace pc_compat::ffx_xbox

extern "C" {

ffxReturnCode_t ffxConfigure(ffxContext* context, const ffxConfigureDescHeader* desc)
{
    return pc_compat::ffx_xbox::ShimFfxConfigure(context, desc);
}

ffxReturnCode_t ffxCreateContext(
    ffxContext* context,
    ffxCreateContextDescHeader* desc,
    const ffxAllocationCallbacks* memCb)
{
    return pc_compat::ffx_xbox::ShimFfxCreateContext(context, desc, memCb);
}

ffxReturnCode_t ffxDestroyContext(ffxContext* context, const ffxAllocationCallbacks* memCb)
{
    return pc_compat::ffx_xbox::ShimFfxDestroyContext(context, memCb);
}

ffxReturnCode_t ffxDispatch(ffxContext* context, const ffxDispatchDescHeader* desc)
{
    return pc_compat::ffx_xbox::ShimFfxDispatch(context, desc);
}

ffxReturnCode_t ffxQuery(ffxContext* context, ffxQueryDescHeader* desc)
{
    return pc_compat::ffx_xbox::ShimFfxQuery(context, desc);
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        ::DisableThreadLibraryCalls(instance);
        pc_compat::ffx_xbox::OnProcessAttach();
    } else if (reason == DLL_PROCESS_DETACH) {
        pc_compat::ffx_xbox::LogShimTelemetrySummary("process_detach");
    }
    return TRUE;
}

