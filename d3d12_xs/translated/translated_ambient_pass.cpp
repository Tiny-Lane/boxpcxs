#include "translated_ambient_pass.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <unordered_map>

namespace pc_compat {
namespace {

using Microsoft::WRL::ComPtr;

constexpr uint32_t kGridW = 64u;
constexpr uint32_t kGridH = 36u;
constexpr uint32_t kGridCells = kGridW * kGridH;
constexpr uint32_t kProbeW = 160u;
constexpr uint32_t kProbeH = 90u;
constexpr uint32_t kProbeCount = kProbeW * kProbeH;

// gridBuffer layout:
//   [0 .. kGridCells - 1]              : coarse tile surface radiance RGB, .w = 1
//   [kGridCells]                       : temporal exponential running mean RGB, .w = initialized
//   [kGridCells + 1 .. 2*kGridCells]   : coarse tile view-space xyz + z^2 solid-angle weight
constexpr uint64_t kGridBufferBytes = uint64_t{2u * kGridCells + 1u} * 16ull;

// probeBuffer layout:
//   3 float4 entries per probe (R, G, B): .xyz = directional first-order dipole, .w = isotropic mean
constexpr uint64_t kProbeBufferBytes = uint64_t{kProbeCount} * 3ull * 16ull;

struct AmbientRootConstants {
    float estimateScale;
    float creaseStrength;
    float creaseRadiusM;
    float nearPlane;
    float tanHalfFovY;
    float temporalAlpha;
    float airCapMultiple;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t flags;
    float constantLevel;
};
static_assert(sizeof(AmbientRootConstants) == 12u * sizeof(uint32_t));

constexpr uint32_t kAmbientFlagConstantMode = 1u << 0u;

enum class EnvMode : uint8_t {
    Off = 0u,
    AutoEstimate = 1u,
    ForceEstimate = 2u,
    AutoConstant = 3u,
    ForceConstant = 4u,
};

struct AmbientEnvConfig {
    EnvMode mode = EnvMode::AutoEstimate;
    float estimateScale = 0.8f;
    float constantLevel = 0.0f;
    float airCapMultiple = 1.5f;
    float creaseStrength = 1.0f;
    float creaseRadiusM = 0.6f;
};

bool ParsePositiveFloat(const char* text, float& outVal) noexcept
{
    if (!text) {
        return false;
    }
    while (*text == ' ' || *text == '\t') {
        ++text;
    }
    if (*text == '\0') {
        return false;
    }
    char* end = nullptr;
    const float v = std::strtof(text, &end);
    if (!end || end == text || !std::isfinite(v) || v <= 0.0f) {
        return false;
    }
    outVal = v;
    return true;
}

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0u; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') {
            ca = static_cast<unsigned char>(ca + ('a' - 'A'));
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = static_cast<unsigned char>(cb + ('a' - 'A'));
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

std::string_view TrimAscii(std::string_view sv) noexcept
{
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1u);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1u);
    }
    return sv;
}

const AmbientEnvConfig& GetAmbientEnvConfig() noexcept
{
    static const AmbientEnvConfig kConfig = []() noexcept -> AmbientEnvConfig {
        AmbientEnvConfig cfg{};
        char buf[64]{};
        const DWORD len = GetEnvironmentVariableA(
            "PC_COMPAT_D3D12_AMBIENT_ESTIMATE", buf, static_cast<DWORD>(sizeof(buf)));
        if (len > 0u && len < sizeof(buf)) {
            const std::string_view sv = TrimAscii(std::string_view(buf, len));
            if (EqualsIgnoreCaseAscii(sv, "0") ||
                EqualsIgnoreCaseAscii(sv, "off") ||
                EqualsIgnoreCaseAscii(sv, "false") ||
                EqualsIgnoreCaseAscii(sv, "no")) {
                cfg.mode = EnvMode::Off;
            } else if (EqualsIgnoreCaseAscii(sv, "1") ||
                       EqualsIgnoreCaseAscii(sv, "on") ||
                       EqualsIgnoreCaseAscii(sv, "auto") ||
                       EqualsIgnoreCaseAscii(sv, "true")) {
                cfg.mode = EnvMode::AutoEstimate;
                cfg.estimateScale = 0.8f;
            } else if (EqualsIgnoreCaseAscii(sv, "force") ||
                       EqualsIgnoreCaseAscii(sv, "always")) {
                cfg.mode = EnvMode::ForceEstimate;
                cfg.estimateScale = 0.8f;
            } else if (sv.size() > 9u && EqualsIgnoreCaseAscii(sv.substr(0u, 9u), "constant:")) {
                float lvl = 0.0f;
                if (ParsePositiveFloat(buf + 9u, lvl)) {
                    cfg.mode = EnvMode::AutoConstant;
                    cfg.constantLevel = lvl;
                } else {
                    cfg.mode = EnvMode::Off;
                }
            } else if (sv.size() > 6u && EqualsIgnoreCaseAscii(sv.substr(0u, 6u), "force:")) {
                float scale = 1.0f;
                if (ParsePositiveFloat(buf + 6u, scale)) {
                    cfg.mode = EnvMode::ForceEstimate;
                    cfg.estimateScale = scale;
                }
            } else {
                float scale = 0.0f;
                if (ParsePositiveFloat(buf, scale)) {
                    cfg.mode = EnvMode::AutoEstimate;
                    cfg.estimateScale = scale;
                }
            }
        }

        char airBuf[32]{};
        const DWORD airLen = GetEnvironmentVariableA(
            "PC_COMPAT_D3D12_AMBIENT_AIR_CAP", airBuf, static_cast<DWORD>(sizeof(airBuf)));
        if (airLen > 0u && airLen < sizeof(airBuf)) {
            const std::string_view airSv = TrimAscii(std::string_view(airBuf, airLen));
            if (EqualsIgnoreCaseAscii(airSv, "0") || EqualsIgnoreCaseAscii(airSv, "off")) {
                cfg.airCapMultiple = 0.0f;
            } else {
                float mult = 0.0f;
                if (ParsePositiveFloat(airBuf, mult)) {
                    cfg.airCapMultiple = mult;
                }
            }
        }

        char creaseBuf[64]{};
        const DWORD creaseLen = GetEnvironmentVariableA(
            "PC_COMPAT_D3D12_AMBIENT_CREASE", creaseBuf, static_cast<DWORD>(sizeof(creaseBuf)));
        if (creaseLen > 0u && creaseLen < sizeof(creaseBuf)) {
            char* comma = std::strchr(creaseBuf, ',');
            if (comma) {
                *comma = '\0';
                char* endPtr = nullptr;
                const float parsed = std::strtof(creaseBuf, &endPtr);
                if (endPtr && endPtr != creaseBuf && std::isfinite(parsed) && parsed >= 0.0f) {
                    cfg.creaseStrength = parsed;
                }
                float r = 0.0f;
                if (ParsePositiveFloat(comma + 1, r)) {
                    cfg.creaseRadiusM = r;
                }
            } else {
                char* endPtr = nullptr;
                const float parsed = std::strtof(creaseBuf, &endPtr);
                if (endPtr && endPtr != creaseBuf && std::isfinite(parsed) && parsed >= 0.0f) {
                    cfg.creaseStrength = parsed;
                }
            }
        }
        return cfg;
    }();
    return kConfig;
}

struct GlobalTelemetryCounters {
    std::atomic<uint64_t> radiance{0ull};
    std::atomic<uint64_t> resolve{0ull};
    std::atomic<uint64_t> air{0ull};
    std::atomic<bool> active{false};
};

GlobalTelemetryCounters& TelemetryCounters() noexcept
{
    static GlobalTelemetryCounters s_counters{};
    return s_counters;
}

std::mutex& DevicePassMapMutex() noexcept
{
    static std::mutex s_mutex;
    return s_mutex;
}

std::unordered_map<ID3D12Device*, std::shared_ptr<ScarlettTranslatedAmbientPass>>& DevicePassMap()
{
    static std::unordered_map<ID3D12Device*, std::shared_ptr<ScarlettTranslatedAmbientPass>> s_map;
    return s_map;
}

HRESULT LoadPinnedSystem32Module(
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

const SystemCompilerProc& GetSystemD3DCompiler() noexcept
{
    static const SystemCompilerProc kProc = []() noexcept -> SystemCompilerProc {
        SystemCompilerProc proc{};
        constexpr wchar_t kSuffix[] = L"\\d3dcompiler_47.dll";
        HMODULE mod = nullptr;
        proc.status = LoadPinnedSystem32Module(kSuffix, ARRAYSIZE(kSuffix), mod);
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
};

const SystemD3D12SerializeProc& GetSystemD3D12Serialize() noexcept
{
    static const SystemD3D12SerializeProc kProc = []() noexcept -> SystemD3D12SerializeProc {
        SystemD3D12SerializeProc proc{};
        constexpr wchar_t kSuffix[] = L"\\d3d12.dll";
        HMODULE mod = nullptr;
        proc.status = LoadPinnedSystem32Module(kSuffix, ARRAYSIZE(kSuffix), mod);
        if (FAILED(proc.status)) {
            return proc;
        }
        proc.serializeV1 = std::bit_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
            GetProcAddress(mod, "D3D12SerializeRootSignature"));
        proc.status = proc.serializeV1 ? S_OK : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        return proc;
    }();
    return kProc;
}

// Clean-room SM 5.1 HLSL compute kernels for coarse screen-space indirect
// radiance estimation, depth-aware directional diffuse fill, and volumetric
// air inscattering clamping.
constexpr char kAmbientCommonHlsl[] = R"hlsl(
static const uint kGridW = 64u;
static const uint kGridH = 36u;
static const uint kGridCells = kGridW * kGridH;
static const uint kProbeW = 160u;
static const uint kProbeH = 90u;
static const float3 kRec709Luma = float3(0.2126f, 0.7152f, 0.0722f);

cbuffer AmbientParams : register(b0)
{
    float g_estimateScale;
    float g_creaseStrength;
    float g_creaseRadiusM;
    float g_nearPlane;
    float g_tanHalfFovY;
    float g_temporalAlpha;
    float g_airCapMultiple;
    uint g_width;
    uint g_height;
    uint g_depth;
    uint g_flags;
    float g_constantLevel;
};

RWStructuredBuffer<float4> g_gridCells : register(u1);
RWStructuredBuffer<float4> g_probeField : register(u2);
)hlsl";

constexpr char kAmbientRadianceHlsl[] = R"hlsl(
RWTexture2D<float3> g_surfaceRadiance : register(u0);

[numthreads(8, 4, 1)]
void DownsampleRadiance(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= kGridW || tid.y >= kGridH) {
        return;
    }
    uint texW = 0u;
    uint texH = 0u;
    g_surfaceRadiance.GetDimensions(texW, texH);
    if (texW == 0u || texH == 0u) {
        g_gridCells[tid.y * kGridW + tid.x] = float4(0.0f, 0.0f, 0.0f, 1.0f);
        return;
    }

    float2 tileScale = float2(texW, texH) / float2(kGridW, kGridH);
    float3 accum = float3(0.0f, 0.0f, 0.0f);
    for (uint sy = 0u; sy < 5u; ++sy) {
        for (uint sx = 0u; sx < 5u; ++sx) {
            float2 sub = (float2(sx, sy) + 0.5f) * 0.2f;
            uint2 px = min(uint2((float2(tid.xy) + sub) * tileScale), uint2(texW - 1u, texH - 1u));
            float3 sampleRgb = g_surfaceRadiance[px];
            bool bad = any(isnan(sampleRgb)) || any(isinf(sampleRgb));
            sampleRgb = bad ? float3(0.0f, 0.0f, 0.0f) : max(sampleRgb, 0.0f);
            float lum = dot(sampleRgb, kRec709Luma);
            float compress = max(1.0f, lum * 0.05f);
            accum += sampleRgb / compress;
        }
    }
    g_gridCells[tid.y * kGridW + tid.x] = float4(accum * 0.04f, 1.0f);
}

[numthreads(1, 1, 1)]
void UpdateTemporalMean()
{
    float3 total = float3(0.0f, 0.0f, 0.0f);
    for (uint i = 0u; i < kGridCells; ++i) {
        total += g_gridCells[i].rgb;
    }
    float3 frameMean = total / float(kGridCells);
    float4 prev = g_gridCells[kGridCells];
    float3 blended = (prev.w > 0.0f) ? lerp(prev.rgb, frameMean, g_temporalAlpha) : frameMean;
    g_gridCells[kGridCells] = float4(blended, 1.0f);
}
)hlsl";

constexpr char kAmbientResolveHlsl[] = R"hlsl(
Texture2D<float> g_sceneDepth : register(t0);
RWTexture2D<uint> g_diffuseLight : register(u0);

float3 ReconstructViewPos(int2 px, float2 dims)
{
    int2 clamped = clamp(px, int2(0, 0), int2(dims) - int2(1, 1));
    float rawDepth = g_sceneDepth.Load(int3(clamped, 0));
    float viewZ = min(g_nearPlane / max(rawDepth, 1e-7f), 1000.0f);
    float2 ndc = (float2(clamped) + 0.5f) / dims * 2.0f - 1.0f;
    float aspect = dims.x / max(dims.y, 1.0f);
    return float3(ndc.x * g_tanHalfFovY * aspect * viewZ, -ndc.y * g_tanHalfFovY * viewZ, viewZ);
}

uint PackRgb9E5(float3 rgb)
{
    float3 clamped = clamp(rgb, 0.0f, 65408.0f);
    float peak = max(clamped.r, max(clamped.g, clamped.b));
    int biasedExp = clamp(int(floor(log2(max(peak, 1e-9f)))) + 16, 0, 31);
    float invScale = exp2(float(24 - biasedExp));
    if (peak * invScale >= 511.5f) {
        biasedExp = min(biasedExp + 1, 31);
        invScale = exp2(float(24 - biasedExp));
    }
    uint3 mant = min(uint3(clamped * invScale + 0.5f), uint3(511u, 511u, 511u));
    return mant.r | (mant.g << 9u) | (mant.b << 18u) | (uint(biasedExp) << 27u);
}

[numthreads(8, 4, 1)]
void ProjectGridPositions(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= kGridW || tid.y >= kGridH) {
        return;
    }
    float2 dims = float2(g_width, g_height);
    int2 px = int2((float2(tid.xy) + 0.5f) * dims / float2(kGridW, kGridH));
    float3 pos = ReconstructViewPos(px, dims);
    g_gridCells[kGridCells + 1u + tid.y * kGridW + tid.x] = float4(pos, pos.z * pos.z);
}

[numthreads(8, 2, 1)]
void AccumulateProbeField(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= kProbeW || tid.y >= kProbeH) {
        return;
    }
    float2 dims = float2(g_width, g_height);
    int2 px = int2((float2(tid.xy) + 0.5f) * dims / float2(kProbeW, kProbeH));
    float3 probePos = ReconstructViewPos(px, dims);
    float smoothSq = 0.25f + 0.0025f * probePos.z * probePos.z;

    float weightSum = 0.0f;
    float3 dirMean = float3(0.0f, 0.0f, 0.0f);
    float3 radMean = float3(0.0f, 0.0f, 0.0f);
    float3 momR = float3(0.0f, 0.0f, 0.0f);
    float3 momG = float3(0.0f, 0.0f, 0.0f);
    float3 momB = float3(0.0f, 0.0f, 0.0f);

    for (uint i = 0u; i < kGridCells; ++i) {
        float4 cellGeom = g_gridCells[kGridCells + 1u + i];
        float3 cellRad = g_gridCells[i].rgb;
        float3 delta = cellGeom.xyz - probePos;
        float distSq = dot(delta, delta);
        float w = cellGeom.w / (distSq + smoothSq);
        float3 unitDir = delta * rsqrt(distSq + 0.25f * smoothSq);
        weightSum += w;
        dirMean += w * unitDir;
        radMean += w * cellRad;
        momR += (w * cellRad.r) * unitDir;
        momG += (w * cellRad.g) * unitDir;
        momB += (w * cellRad.b) * unitDir;
    }

    float invW = 1.0f / max(weightSum, 1e-6f);
    radMean *= invW;
    dirMean *= invW;

    uint baseIdx = (tid.y * kProbeW + tid.x) * 3u;
    g_probeField[baseIdx + 0u] = float4(momR * invW - radMean.r * dirMean, radMean.r);
    g_probeField[baseIdx + 1u] = float4(momG * invW - radMean.g * dirMean, radMean.g);
    g_probeField[baseIdx + 2u] = float4(momB * invW - radMean.b * dirMean, radMean.b);
}

[numthreads(8, 8, 1)]
void ApplyDiffuseEstimate(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= g_width || tid.y >= g_height) {
        return;
    }
    float2 dims = float2(g_width, g_height);
    int2 px = int2(tid.xy);
    float3 posC = ReconstructViewPos(px, dims);
    float3 posL = ReconstructViewPos(px + int2(-1, 0), dims);
    float3 posR = ReconstructViewPos(px + int2(1, 0), dims);
    float3 posU = ReconstructViewPos(px + int2(0, -1), dims);
    float3 posD = ReconstructViewPos(px + int2(0, 1), dims);

    float3 dpdx = (abs(posL.z - posC.z) < abs(posR.z - posC.z)) ? (posC - posL) : (posR - posC);
    float3 dpdy = (abs(posU.z - posC.z) < abs(posD.z - posC.z)) ? (posC - posU) : (posD - posC);
    float3 normalV = normalize(cross(dpdy, dpdx) + float3(0.0f, 0.0f, -1e-9f));
    if (dot(normalV, posC) > 0.0f) {
        normalV = -normalV;
    }

    float ign = frac(52.9829189f * frac(dot(float2(px), float2(0.06711056f, 0.00583715f))));
    float visibility = 1.0f;
    float screenRadiusPx = min(g_creaseRadiusM * dims.y / max(2.0f * g_tanHalfFovY * posC.z, 1e-4f), 128.0f);
    if (g_creaseStrength > 0.0f && screenRadiusPx >= 1.5f && posC.z < 400.0f) {
        float occSum = 0.0f;
        const int kTapCount = 12;
        float invRadiusSq = 1.0f / max(g_creaseRadiusM * g_creaseRadiusM, 1e-4f);
        for (int s = 0; s < kTapCount; ++s) {
            float angle = float(s) * 2.3999632f + ign * 6.2831853f;
            float radial = sqrt((float(s) + 0.5f) / float(kTapCount)) * screenRadiusPx;
            int2 tapOffset = int2(round(float2(cos(angle), sin(angle)) * radial));
            float3 diff = ReconstructViewPos(px + tapOffset, dims) - posC;
            float distSq = dot(diff, diff);
            float elevation = dot(diff, normalV) - 0.004f * posC.z - 0.005f;
            float falloff = saturate(1.0f - distSq * invRadiusSq);
            occSum += max(elevation, 0.0f) * rsqrt(distSq + 1e-6f) * falloff;
        }
        visibility = saturate(1.0f - g_creaseStrength * (2.0f / float(kTapCount)) * occSum);
    }

    if ((g_flags & 1u) != 0u && g_constantLevel > 0.0f) {
        float3 flatRgb = float3(1.0f, 0.98f, 0.94f) * (g_constantLevel * visibility);
        g_diffuseLight[px] = PackRgb9E5(flatRgb);
        return;
    }

    float2 latticeCoord = (float2(px) + 0.5f) / dims * float2(kProbeW, kProbeH) - 0.5f + (ign - 0.5f) * 0.5f;
    int2 baseCell = int2(floor(latticeCoord));
    float2 fracCell = latticeCoord - float2(baseCell);

    float4 accR = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float4 accG = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float4 accB = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float accW = 0.0f;

    [unroll]
    for (int corner = 0; corner < 4; ++corner) {
        int2 q = clamp(baseCell + int2(corner & 1, corner >> 1), int2(0, 0), int2(kProbeW - 1, kProbeH - 1));
        int2 qPx = int2((float2(q) + 0.5f) * dims / float2(kProbeW, kProbeH));
        float qz = ReconstructViewPos(qPx, dims).z;
        float bx = ((corner & 1) != 0) ? fracCell.x : (1.0f - fracCell.x);
        float by = ((corner >> 1) != 0) ? fracCell.y : (1.0f - fracCell.y);
        float w = (bx * by + 1e-3f) / (0.02f + abs(qz - posC.z) / max(posC.z, 1e-3f));
        uint idx = (uint(q.y) * kProbeW + uint(q.x)) * 3u;
        accR += w * g_probeField[idx + 0u];
        accG += w * g_probeField[idx + 1u];
        accB += w * g_probeField[idx + 2u];
        accW += w;
    }

    float invAcc = 1.0f / max(accW, 1e-6f);
    float3 isoMean = float3(accR.w, accG.w, accB.w) * invAcc;
    float3 dirBoost = float3(dot(accR.xyz, normalV), dot(accG.xyz, normalV), dot(accB.xyz, normalV)) * invAcc;
    float3 estimated = clamp(isoMean + 1.2f * dirBoost, 0.2f * isoMean, 2.5f * isoMean);
    float3 roomMean = g_gridCells[kGridCells].rgb;
    float3 finalRgb = lerp(estimated, roomMean, 0.2f) * (g_estimateScale * visibility);
    g_diffuseLight[px] = PackRgb9E5(finalRgb);
}
)hlsl";

constexpr char kAmbientAirHlsl[] = R"hlsl(
RWTexture3D<float3> g_airVolume : register(u0);

[numthreads(8, 8, 2)]
void ClampVolumetricAir(uint3 tid : SV_DispatchThreadID)
{
    uint volW = 0u;
    uint volH = 0u;
    uint volD = 0u;
    g_airVolume.GetDimensions(volW, volH, volD);
    if (tid.x >= volW || tid.y >= volH || tid.z >= volD) {
        return;
    }
    uint2 probeCoord = min(
        uint2((float2(tid.xy) + 0.5f) / float2(volW, volH) * float2(kProbeW, kProbeH)),
        uint2(kProbeW - 1u, kProbeH - 1u));
    uint baseIdx = (probeCoord.y * kProbeW + probeCoord.x) * 3u;
    float3 dirRad = float3(
        g_probeField[baseIdx + 0u].w,
        g_probeField[baseIdx + 1u].w,
        g_probeField[baseIdx + 2u].w);
    float sliceT = float(tid.z) / float(max(volD, 1u));
    float roomLuma = dot(g_gridCells[kGridCells].rgb, kRec709Luma);
    float dirLuma = dot(dirRad, kRec709Luma);
    float maxLuma = g_airCapMultiple * lerp(roomLuma, dirLuma, sliceT);

    float3 curRgb = g_airVolume[tid];
    float curLuma = dot(curRgb, kRec709Luma);
    if (curLuma > maxLuma && curLuma > 1e-6f) {
        g_airVolume[tid] = curRgb * (maxLuma / curLuma);
    }
}
)hlsl";

HRESULT CreateDefaultUavBuffer(
    ID3D12Device* device,
    uint64_t bytes,
    ComPtr<ID3D12Resource>& out) noexcept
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
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    return device->CreateCommittedResource(
        &heap,
        D3D12_HEAP_FLAG_NONE,
        &desc,
        D3D12_RESOURCE_STATE_COMMON,
        nullptr,
        IID_PPV_ARGS(out.ReleaseAndGetAddressOf()));
}

HRESULT BuildAmbientRootSignature(
    ID3D12Device* device,
    bool withDepthSrv,
    ComPtr<ID3D12RootSignature>& outRootSig) noexcept
{
    const auto& ser = GetSystemD3D12Serialize();
    if (FAILED(ser.status) || !ser.serializeV1) {
        return FAILED(ser.status) ? ser.status : E_FAIL;
    }

    D3D12_DESCRIPTOR_RANGE srvRange{};
    srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors = 1u;
    srvRange.BaseShaderRegister = 0u;
    srvRange.RegisterSpace = 0u;
    srvRange.OffsetInDescriptorsFromTableStart = 0u;

    D3D12_DESCRIPTOR_RANGE uavRange{};
    uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uavRange.NumDescriptors = 1u;
    uavRange.BaseShaderRegister = 0u;
    uavRange.RegisterSpace = 0u;
    uavRange.OffsetInDescriptorsFromTableStart = 0u;

    std::array<D3D12_ROOT_PARAMETER, 5u> params{};
    UINT count = 0u;

    // Param 0: b0 12x 32-bit root constants
    params[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[count].Constants.ShaderRegister = 0u;
    params[count].Constants.RegisterSpace = 0u;
    params[count].Constants.Num32BitValues = 12u;
    params[count].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    ++count;

    if (withDepthSrv) {
        // Param 1: DescriptorTable(SRV t0)
        params[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[count].DescriptorTable.NumDescriptorRanges = 1u;
        params[count].DescriptorTable.pDescriptorRanges = &srvRange;
        params[count].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        ++count;
    }

    // Param 1 (no-depth) or 2 (with-depth): DescriptorTable(UAV u0)
    params[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[count].DescriptorTable.NumDescriptorRanges = 1u;
    params[count].DescriptorTable.pDescriptorRanges = &uavRange;
    params[count].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    ++count;

    // Root UAV u1 (coarse grid buffer)
    params[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[count].Descriptor.ShaderRegister = 1u;
    params[count].Descriptor.RegisterSpace = 0u;
    params[count].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    ++count;

    // Root UAV u2 (directional probe field buffer)
    params[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[count].Descriptor.ShaderRegister = 2u;
    params[count].Descriptor.RegisterSpace = 0u;
    params[count].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    ++count;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = count;
    rsDesc.pParameters = params.data();
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> serialized;
    ComPtr<ID3DBlob> errors;
    const HRESULT serHr = ser.serializeV1(
        &rsDesc, D3D_ROOT_SIGNATURE_VERSION_1_0,
        serialized.GetAddressOf(), errors.GetAddressOf());
    if (FAILED(serHr) || !serialized) {
        return FAILED(serHr) ? serHr : E_FAIL;
    }
    return device->CreateRootSignature(
        0u, serialized->GetBufferPointer(), serialized->GetBufferSize(),
        IID_PPV_ARGS(outRootSig.ReleaseAndGetAddressOf()));
}

HRESULT CompileComputePso(
    ID3D12Device* device,
    ID3D12RootSignature* rootSig,
    const char* partSource,
    const char* entryPoint,
    ComPtr<ID3D12PipelineState>& outPso) noexcept
{
    const auto& comp = GetSystemD3DCompiler();
    if (FAILED(comp.status) || !comp.compile) {
        return FAILED(comp.status) ? comp.status : E_FAIL;
    }
    const size_t commonLen = std::strlen(kAmbientCommonHlsl);
    const size_t partLen = std::strlen(partSource);
    std::string combined;
    try {
        combined.reserve(commonLen + partLen + 2u);
        combined.append(kAmbientCommonHlsl, commonLen);
        combined.push_back('\n');
        combined.append(partSource, partLen);
    } catch (...) {
        return E_OUTOFMEMORY;
    }

    ComPtr<ID3DBlob> bytecode;
    ComPtr<ID3DBlob> errors;
    const HRESULT compHr = comp.compile(
        combined.data(),
        combined.size(),
        "translated_ambient_pass.hlsl",
        nullptr,
        nullptr,
        entryPoint,
        "cs_5_1",
        D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_ENABLE_STRICTNESS,
        0u,
        bytecode.GetAddressOf(),
        errors.GetAddressOf());
    if (FAILED(compHr) || !bytecode) {
        return FAILED(compHr) ? compHr : E_FAIL;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = rootSig;
    desc.CS.pShaderBytecode = bytecode->GetBufferPointer();
    desc.CS.BytecodeLength = bytecode->GetBufferSize();
    return device->CreateComputePipelineState(&desc, IID_PPV_ARGS(outPso.ReleaseAndGetAddressOf()));
}

void EmitUavBarrier(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* res = nullptr) noexcept
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = res;
    cmdList->ResourceBarrier(1u, &b);
}

uint32_t DivRoundUp(uint32_t value, uint32_t divisor) noexcept
{
    return (value + divisor - 1u) / divisor;
}

} // namespace

ScarlettTranslatedAmbientPass::ScarlettTranslatedAmbientPass(ID3D12Device* device) noexcept
    : device_(device)
{
}

bool ScarlettTranslatedAmbientPass::ShouldRunForBvhState(bool bvhHasBuiltWrites) noexcept
{
    const auto& cfg = GetAmbientEnvConfig();
    switch (cfg.mode) {
    case EnvMode::Off:
        return false;
    case EnvMode::AutoEstimate:
    case EnvMode::AutoConstant:
        return !bvhHasBuiltWrites;
    case EnvMode::ForceEstimate:
    case EnvMode::ForceConstant:
        return true;
    default:
        return false;
    }
}

std::shared_ptr<ScarlettTranslatedAmbientPass>
ScarlettTranslatedAmbientPass::AcquireForDevice(ID3D12Device* device) noexcept
try
{
    if (!device) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(DevicePassMapMutex());
    auto& map = DevicePassMap();
    auto it = map.find(device);
    if (it != map.end()) {
        return it->second;
    }
    auto pass = std::make_shared<ScarlettTranslatedAmbientPass>(device);
    map.emplace(device, pass);
    return pass;
}
catch (...) {
    return nullptr;
}

void ScarlettTranslatedAmbientPass::ReleaseForDevice(ID3D12Device* device) noexcept
{
    if (!device) {
        return;
    }
    std::shared_ptr<ScarlettTranslatedAmbientPass> removed;
    {
        std::lock_guard<std::mutex> lock(DevicePassMapMutex());
        auto& map = DevicePassMap();
        const auto it = map.find(device);
        if (it != map.end()) {
            removed = std::move(it->second);
            map.erase(it);
        }
    }
    (void)removed;
}

ScarlettTranslatedAmbientPass::TelemetrySnapshot
ScarlettTranslatedAmbientPass::SnapshotGlobalTelemetry() noexcept
{
    const auto& c = TelemetryCounters();
    TelemetrySnapshot snap{};
    snap.radiance = c.radiance.load(std::memory_order_relaxed);
    snap.resolve = c.resolve.load(std::memory_order_relaxed);
    snap.air = c.air.load(std::memory_order_relaxed);
    snap.active = c.active.load(std::memory_order_relaxed);
    return snap;
}

HRESULT ScarlettTranslatedAmbientPass::EnsureInitialized() noexcept
{
    std::lock_guard<std::mutex> lock(initMutex_);
    if (initAttempted_) {
        return initStatus_;
    }
    initAttempted_ = true;
    if (!device_) {
        initStatus_ = E_INVALIDARG;
        return initStatus_;
    }

    HRESULT hr = BuildAmbientRootSignature(device_.Get(), false, rootNoDepth_);
    if (SUCCEEDED(hr)) {
        hr = BuildAmbientRootSignature(device_.Get(), true, rootWithDepth_);
    }
    if (SUCCEEDED(hr)) {
        hr = CompileComputePso(
            device_.Get(), rootNoDepth_.Get(), kAmbientRadianceHlsl, "DownsampleRadiance", psoDownsample_);
    }
    if (SUCCEEDED(hr)) {
        hr = CompileComputePso(
            device_.Get(), rootNoDepth_.Get(), kAmbientRadianceHlsl, "UpdateTemporalMean", psoTemporalMean_);
    }
    if (SUCCEEDED(hr)) {
        hr = CompileComputePso(
            device_.Get(), rootWithDepth_.Get(), kAmbientResolveHlsl, "ProjectGridPositions", psoProjectGrid_);
    }
    if (SUCCEEDED(hr)) {
        hr = CompileComputePso(
            device_.Get(), rootWithDepth_.Get(), kAmbientResolveHlsl, "AccumulateProbeField", psoAccumulateProbes_);
    }
    if (SUCCEEDED(hr)) {
        hr = CompileComputePso(
            device_.Get(), rootWithDepth_.Get(), kAmbientResolveHlsl, "ApplyDiffuseEstimate", psoApplyDiffuse_);
    }
    if (SUCCEEDED(hr)) {
        hr = CompileComputePso(
            device_.Get(), rootNoDepth_.Get(), kAmbientAirHlsl, "ClampVolumetricAir", psoClampAir_);
    }
    if (SUCCEEDED(hr)) {
        hr = CreateDefaultUavBuffer(device_.Get(), kGridBufferBytes, gridBuffer_);
    }
    if (SUCCEEDED(hr)) {
        hr = CreateDefaultUavBuffer(device_.Get(), kProbeBufferBytes, probeBuffer_);
    }
    if (SUCCEEDED(hr)) {
        (void)gridBuffer_->SetName(L"ScarlettAmbient_RadianceGrid");
        (void)probeBuffer_->SetName(L"ScarlettAmbient_ProbeField");
    } else {
        rootNoDepth_.Reset();
        rootWithDepth_.Reset();
        psoDownsample_.Reset();
        psoTemporalMean_.Reset();
        psoProjectGrid_.Reset();
        psoAccumulateProbes_.Reset();
        psoApplyDiffuse_.Reset();
        psoClampAir_.Reset();
        gridBuffer_.Reset();
        probeBuffer_.Reset();
    }
    initStatus_ = hr;
    return initStatus_;
}

bool ScarlettTranslatedAmbientPass::RecordAfterDispatch(
    ID3D12GraphicsCommandList* cmdList,
    Role role,
    const Views& views,
    bool bvhHasBuiltWrites,
    RetainObjectFn retainFn,
    void* retainCtx) noexcept
{
    if (!cmdList || role == Role::None || views.imageHandle.ptr == 0ull ||
        views.width == 0u || views.height == 0u) {
        return false;
    }

    const bool activeNow = ShouldRunForBvhState(bvhHasBuiltWrites);
    auto& tel = TelemetryCounters();
    tel.active.store(activeNow, std::memory_order_relaxed);
    if (!activeNow) {
        return false;
    }

    const auto& cfg = GetAmbientEnvConfig();
    const bool constantMode =
        (cfg.mode == EnvMode::AutoConstant || cfg.mode == EnvMode::ForceConstant);

    if (role == Role::VolumetricInscattering) {
        if (constantMode || cfg.airCapMultiple <= 0.0f || views.depthSlices == 0u ||
            !hasRadianceHistory_.load(std::memory_order_acquire)) {
            return false;
        }
    } else if (role == Role::ScreenProbesResolve) {
        if (views.depthHandle.ptr == 0ull) {
            return false;
        }
        if (!constantMode && !hasRadianceHistory_.load(std::memory_order_acquire)) {
            return false;
        }
    }

    if (FAILED(EnsureInitialized())) {
        return false;
    }

    auto retain = [&](IUnknown* obj) noexcept -> bool {
        return !retainFn || !obj || retainFn(retainCtx, obj);
    };
    if (!retain(gridBuffer_.Get()) || !retain(probeBuffer_.Get())) {
        return false;
    }

    AmbientRootConstants rc{};
    rc.estimateScale = cfg.estimateScale;
    rc.creaseStrength = cfg.creaseStrength;
    rc.creaseRadiusM = cfg.creaseRadiusM;
    rc.nearPlane = 0.1f;
    rc.tanHalfFovY = 0.45f;
    rc.temporalAlpha = 0.04f;
    rc.airCapMultiple = cfg.airCapMultiple;
    rc.width = views.width;
    rc.height = views.height;
    rc.depth = views.depthSlices;
    rc.flags = constantMode ? kAmbientFlagConstantMode : 0u;
    rc.constantLevel = cfg.constantLevel;

    const D3D12_GPU_VIRTUAL_ADDRESS gridVa = gridBuffer_->GetGPUVirtualAddress();
    const D3D12_GPU_VIRTUAL_ADDRESS probeVa = probeBuffer_->GetGPUVirtualAddress();

    EmitUavBarrier(cmdList);
    if (role == Role::ScreenSpaceRadiance) {
        if (!retain(rootNoDepth_.Get()) || !retain(psoDownsample_.Get()) || !retain(psoTemporalMean_.Get())) {
            return false;
        }
        cmdList->SetComputeRootSignature(rootNoDepth_.Get());
        cmdList->SetComputeRoot32BitConstants(0u, 12u, &rc, 0u);
        cmdList->SetComputeRootDescriptorTable(1u, views.imageHandle);
        cmdList->SetComputeRootUnorderedAccessView(2u, gridVa);
        cmdList->SetComputeRootUnorderedAccessView(3u, probeVa);

        cmdList->SetPipelineState(psoDownsample_.Get());
        cmdList->Dispatch(kGridW / 8u, kGridH / 4u, 1u);
        EmitUavBarrier(cmdList, gridBuffer_.Get());

        cmdList->SetPipelineState(psoTemporalMean_.Get());
        cmdList->Dispatch(1u, 1u, 1u);
        EmitUavBarrier(cmdList, gridBuffer_.Get());

        hasRadianceHistory_.store(true, std::memory_order_release);
        tel.radiance.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }

    if (role == Role::ScreenProbesResolve) {
        if (!retain(rootWithDepth_.Get()) || !retain(psoApplyDiffuse_.Get())) {
            return false;
        }
        if (!constantMode && (!retain(psoProjectGrid_.Get()) || !retain(psoAccumulateProbes_.Get()))) {
            return false;
        }
        cmdList->SetComputeRootSignature(rootWithDepth_.Get());
        cmdList->SetComputeRoot32BitConstants(0u, 12u, &rc, 0u);
        cmdList->SetComputeRootDescriptorTable(1u, views.depthHandle);
        cmdList->SetComputeRootDescriptorTable(2u, views.imageHandle);
        cmdList->SetComputeRootUnorderedAccessView(3u, gridVa);
        cmdList->SetComputeRootUnorderedAccessView(4u, probeVa);

        if (!constantMode) {
            cmdList->SetPipelineState(psoProjectGrid_.Get());
            cmdList->Dispatch(kGridW / 8u, kGridH / 4u, 1u);
            EmitUavBarrier(cmdList, gridBuffer_.Get());

            cmdList->SetPipelineState(psoAccumulateProbes_.Get());
            cmdList->Dispatch(kProbeW / 8u, kProbeH / 2u, 1u);
            EmitUavBarrier(cmdList, probeBuffer_.Get());
        }

        cmdList->SetPipelineState(psoApplyDiffuse_.Get());
        cmdList->Dispatch(DivRoundUp(views.width, 8u), DivRoundUp(views.height, 8u), 1u);
        EmitUavBarrier(cmdList);

        tel.resolve.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }

    if (role == Role::VolumetricInscattering) {
        if (!retain(rootNoDepth_.Get()) || !retain(psoClampAir_.Get())) {
            return false;
        }
        cmdList->SetComputeRootSignature(rootNoDepth_.Get());
        cmdList->SetComputeRoot32BitConstants(0u, 12u, &rc, 0u);
        cmdList->SetComputeRootDescriptorTable(1u, views.imageHandle);
        cmdList->SetComputeRootUnorderedAccessView(2u, gridVa);
        cmdList->SetComputeRootUnorderedAccessView(3u, probeVa);

        cmdList->SetPipelineState(psoClampAir_.Get());
        cmdList->Dispatch(
            DivRoundUp(views.width, 8u),
            DivRoundUp(views.height, 8u),
            DivRoundUp(views.depthSlices, 2u));
        EmitUavBarrier(cmdList);

        tel.air.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }

    return false;
}

} // namespace pc_compat
