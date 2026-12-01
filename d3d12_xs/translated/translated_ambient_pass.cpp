#include "translated_ambient_pass.h"
#include "translated_runtime_helpers.h"
#include "../uma_upload/uma_upload_recorder.h"

#include <algorithm>
#include <array>
#include <atomic>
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
//   [kGridCells + 1]                   : probe field validity in .w
//   [kGridCells + 2 .. 2*kGridCells+1] : coarse tile view-space xyz + z^2 solid-angle weight
constexpr uint64_t kGridBufferBytes = uint64_t{2u * kGridCells + 2u} * 16ull;
constexpr uint64_t kHistoryOffset = uint64_t{kGridCells} * 16ull;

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
    // Approximate lighting is a diagnostic override, never the normal rendering
    // path. Preserve the title shader's actual UAV output by default.
    EnvMode mode = EnvMode::Off;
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
    std::atomic<uint64_t> matchedPso{0ull};
    std::atomic<uint64_t> dispatchesSeen{0ull};
    std::atomic<uint64_t> indirectSeen{0ull};
    std::atomic<uint64_t> resolveFail{0ull};
    std::atomic<uint64_t> shapeFail{0ull};
    std::atomic<uint64_t> leftOutRtResolvePso{0ull};
    std::atomic<uint64_t> leftOutActivateRaysPso{0ull};
    std::atomic<uint64_t> leftOutDispatches{0ull};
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

// Clean-room SM 5.1 HLSL compute kernels for coarse screen-space indirect
// radiance estimation, depth-aware directional diffuse fill, and volumetric
// air inscattering clamping.
constexpr char kAmbientCommonHlsl[] = R"hlsl(
static const uint kGridW = 64u;
static const uint kGridH = 36u;
static const uint kGridCells = kGridW * kGridH;
static const uint kRoomMean = kGridCells;
static const uint kProbeValidity = kGridCells + 1u;
static const uint kGridGeometry = kGridCells + 2u;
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

bool IsFiniteFloat(float x)
{
    return (asuint(x) & 0x7FFFFFFFu) < 0x7F800000u;
}

bool IsNonNegFiniteFloat(float x)
{
    return asuint(x) < 0x7F800000u;
}

bool HasBadFloat3(float3 v)
{
    uint3 a = asuint(v) & 0x7FFFFFFFu;
    return (a.x >= 0x7F800000u) || (a.y >= 0x7F800000u) || (a.z >= 0x7F800000u);
}

bool IsValidRoomMean(float4 room)
{
    return room.w == 1.0f && !HasBadFloat3(room.rgb) && all(room.rgb >= 0.0f);
}

bool HasBadFloat4(float4 v)
{
    uint4 a = asuint(v) & 0x7FFFFFFFu;
    return (a.x >= 0x7F800000u) || (a.y >= 0x7F800000u) ||
           (a.z >= 0x7F800000u) || (a.w >= 0x7F800000u);
}

float3 SanitizeRgbOrZero(float3 v, float maxVal)
{
    float3 result = float3(0.0f, 0.0f, 0.0f);
    if (!HasBadFloat3(v)) {
        result = clamp(v, float3(0.0f, 0.0f, 0.0f), float3(maxVal, maxVal, maxVal));
    }
    return result;
}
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
            float3 sampleRgb = SanitizeRgbOrZero(g_surfaceRadiance[px], 65000.0f);
            float lum = dot(sampleRgb, kRec709Luma);
            float maxCh = max(sampleRgb.r, max(sampleRgb.g, sampleRgb.b));
            // Compress by both luminance and peak channel so single-channel HDR
            // fireflies cannot poison the coarse grid or trigger feedback loops.
            float compress = max(1.0f, max(lum, maxCh) * 0.05f);
            accum += min(sampleRgb / compress, float3(20.0f, 20.0f, 20.0f));
        }
    }
    g_gridCells[tid.y * kGridW + tid.x] = float4(accum * 0.04f, 1.0f);
}

[numthreads(1, 1, 1)]
void UpdateTemporalMean()
{
    float3 total = float3(0.0f, 0.0f, 0.0f);
    for (uint i = 0u; i < kGridCells; ++i) {
        total += SanitizeRgbOrZero(g_gridCells[i].rgb, 20.0f);
    }
    float3 frameMean = SanitizeRgbOrZero(total / float(kGridCells), 20.0f);
    float4 prev = g_gridCells[kRoomMean];
    bool hasHistory = IsValidRoomMean(prev);
    float3 prevSafe = hasHistory ? SanitizeRgbOrZero(prev.rgb, 20.0f) : frameMean;
    float frameLuma = dot(frameMean, kRec709Luma);
    float prevLuma = dot(prevSafe, kRec709Luma);
    // Fast-decay stale bright history on black/title-card cuts and sudden
    // bright-to-dark scene cuts so outdoor color does not blow out dark rooms.
    float alpha = g_temporalAlpha;
    if (frameLuma < 1e-4f) {
        alpha = 0.5f;
    } else if (hasHistory && prevLuma > max(frameLuma * 8.0f, 0.25f)) {
        alpha = 0.35f;
    }
    float3 blended = hasHistory ? lerp(prevSafe, frameMean, alpha) : frameMean;
    g_gridCells[kRoomMean] = float4(blended, 1.0f);
}
)hlsl";

constexpr char kAmbientResolveHlsl[] = R"hlsl(
Texture2D<float> g_sceneDepth : register(t0);
RWTexture2D<uint> g_diffuseLight : register(u0);

float3 ReconstructViewPos(int2 px, float2 dims)
{
    int2 clamped = clamp(px, int2(0, 0), int2(dims) - int2(1, 1));
    float rawDepth = g_sceneDepth.Load(int3(clamped, 0));
    float viewZ = (IsNonNegFiniteFloat(rawDepth) && rawDepth > 0.0f && rawDepth <= 1.0f)
        ? min(g_nearPlane / max(rawDepth, 1e-7f), 1000.0f) : 1000.0f;
    float2 ndc = (float2(clamped) + 0.5f) / dims * 2.0f - 1.0f;
    float aspect = dims.x / max(dims.y, 1.0f);
    return float3(ndc.x * g_tanHalfFovY * aspect * viewZ, -ndc.y * g_tanHalfFovY * viewZ, viewZ);
}

uint PackRgb9E5(float3 rgb)
{
    float3 clamped = SanitizeRgbOrZero(rgb, 65408.0f);
    float peak = max(clamped.r, max(clamped.g, clamped.b));
    uint packed = 0u;
    if (IsNonNegFiniteFloat(peak) && peak > 1e-9f) {
        int biasedExp = clamp(int(floor(log2(max(peak, 1e-9f)))) + 16, 0, 31);
        float invScale = exp2(float(24 - biasedExp));
        if (peak * invScale >= 511.5f) {
            biasedExp = min(biasedExp + 1, 31);
            invScale = exp2(float(24 - biasedExp));
        }
        uint3 mant = min(uint3(clamped * invScale + 0.5f), uint3(511u, 511u, 511u));
        packed = (mant.r & 511u) | ((mant.g & 511u) << 9u) | ((mant.b & 511u) << 18u) | ((uint(biasedExp) & 31u) << 27u);
    }
    return packed;
}

float3 UnpackRgb9E5(uint packed)
{
    float scale = exp2(float(packed >> 27u) - 24.0f);
    return float3(
        float(packed & 511u),
        float((packed >> 9u) & 511u),
        float((packed >> 18u) & 511u)) * scale;
}

void FillMissingDiffuse(int2 px, float3 estimate)
{
    // Preserve valid title/sky diffuse lighting while raising dark unlit
    // pixels to the spatial estimate and scrubbing probe-memory garbage.
    float3 existing = UnpackRgb9E5(g_diffuseLight[px]);
    existing = float3(
        IsNonNegFiniteFloat(existing.r) ? existing.r : 0.0f,
        IsNonNegFiniteFloat(existing.g) ? existing.g : 0.0f,
        IsNonNegFiniteFloat(existing.b) ? existing.b : 0.0f);
    // Drop magenta/violet probe-memory garbage while keeping sky and sunset tones.
    if (existing.g < 0.5f * min(existing.r, existing.b) && max(existing.r, existing.b) > 0.02f) {
        existing = float3(0.0f, 0.0f, 0.0f);
    }
    if (existing.b > 2.5f * existing.g && existing.b > existing.r && existing.b > 0.02f) {
        existing = float3(0.0f, 0.0f, 0.0f);
    }
    float3 safeEstimate = SanitizeRgbOrZero(estimate, 16.0f);
    float maxExistingLuma = max(dot(safeEstimate, kRec709Luma) * 4.0f, 1e-6f);
    float existingLuma = dot(existing, kRec709Luma);
    if (existingLuma > maxExistingLuma) {
        existing *= maxExistingLuma / max(existingLuma, 1e-6f);
    }
    g_diffuseLight[px] = PackRgb9E5(max(existing, safeEstimate));
}

[numthreads(8, 4, 1)]
void ProjectGridPositions(uint3 tid : SV_DispatchThreadID)
{
    [branch]
    if (tid.x >= kGridW || tid.y >= kGridH || !IsValidRoomMean(g_gridCells[kRoomMean])) {
        return;
    }
    float2 dims = float2(g_width, g_height);
    int2 px = int2((float2(tid.xy) + 0.5f) * dims / float2(kGridW, kGridH));
    float3 pos = ReconstructViewPos(px, dims);
    g_gridCells[kGridGeometry + tid.y * kGridW + tid.x] = float4(pos, pos.z * pos.z);
}

[numthreads(8, 2, 1)]
void AccumulateProbeField(uint3 tid : SV_DispatchThreadID)
{
    [branch]
    if (tid.x >= kProbeW || tid.y >= kProbeH || !IsValidRoomMean(g_gridCells[kRoomMean])) {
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
        float4 cellGeom = g_gridCells[kGridGeometry + i];
        if (HasBadFloat4(cellGeom) || cellGeom.w < 0.0f) {
            continue;
        }
        float3 cellRad = SanitizeRgbOrZero(g_gridCells[i].rgb, 20.0f);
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

    float invW = (IsNonNegFiniteFloat(weightSum) && weightSum > 1e-6f) ? (1.0f / weightSum) : 0.0f;
    radMean *= invW;
    dirMean *= invW;

    float4 outR = float4(momR * invW - radMean.r * dirMean, radMean.r);
    float4 outG = float4(momG * invW - radMean.g * dirMean, radMean.g);
    float4 outB = float4(momB * invW - radMean.b * dirMean, radMean.b);
    uint baseIdx = (tid.y * kProbeW + tid.x) * 3u;
    g_probeField[baseIdx + 0u] = HasBadFloat4(outR) ? float4(0.0f, 0.0f, 0.0f, 0.0f) : outR;
    g_probeField[baseIdx + 1u] = HasBadFloat4(outG) ? float4(0.0f, 0.0f, 0.0f, 0.0f) : outG;
    g_probeField[baseIdx + 2u] = HasBadFloat4(outB) ? float4(0.0f, 0.0f, 0.0f, 0.0f) : outB;
    // The post-dispatch UAV barrier publishes this marker and all probe groups.
    if (all(tid.xy == 0u)) {
        g_gridCells[kProbeValidity] = float4(0.0f, 0.0f, 0.0f, 1.0f);
    }
}

[numthreads(8, 8, 1)]
void ApplyDiffuseEstimate(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= g_width || tid.y >= g_height) {
        return;
    }
    const bool constantMode = (g_flags & 1u) != 0u && g_constantLevel > 0.0f;
    float4 room = 0.0f;
    [branch]
    if (!constantMode) {
        room = g_gridCells[kRoomMean];
        if (!IsValidRoomMean(room) || g_gridCells[kProbeValidity].w != 1.0f) {
            // Preserve the title's diffuse output before history is ready.
            return;
        }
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
    float3 rawCross = cross(dpdy, dpdx);
    float crossLenSq = dot(rawCross, rawCross);
    float3 normalV = (IsNonNegFiniteFloat(crossLenSq) && crossLenSq > 1e-12f)
        ? (rawCross * rsqrt(crossLenSq))
        : float3(0.0f, 0.0f, -1.0f);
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

    if (constantMode) {
        float3 flatRgb = float3(1.0f, 0.98f, 0.94f) * (g_constantLevel * visibility);
        FillMissingDiffuse(px, flatRgb);
        return;
    }

    float3 roomSafe = SanitizeRgbOrZero(room.rgb, 20.0f);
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
        float4 pR = g_probeField[idx + 0u];
        float4 pG = g_probeField[idx + 1u];
        float4 pB = g_probeField[idx + 2u];
        if (HasBadFloat4(pR) || HasBadFloat4(pG) || HasBadFloat4(pB)) {
            continue;
        }
        accR += w * pR;
        accG += w * pG;
        accB += w * pB;
        accW += w;
    }

    float invAcc = (IsNonNegFiniteFloat(accW) && accW > 1e-6f) ? (1.0f / accW) : 0.0f;
    float3 isoMean = SanitizeRgbOrZero(float3(accR.w, accG.w, accB.w) * invAcc, 20.0f);
    float3 dirBoost = float3(dot(accR.xyz, normalV), dot(accG.xyz, normalV), dot(accB.xyz, normalV)) * invAcc;
    if (HasBadFloat3(dirBoost)) {
        dirBoost = float3(0.0f, 0.0f, 0.0f);
    }
    float3 estimated = clamp(isoMean + 1.2f * dirBoost, 0.2f * isoMean, 2.0f * isoMean);
    float3 finalRgb = lerp(estimated, roomSafe, 0.2f) * (g_estimateScale * visibility);
    FillMissingDiffuse(px, finalRgb);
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
    float3 curRgb = g_airVolume[tid];
    bool dirty = false;
    if (HasBadFloat3(curRgb)) {
        // Zero the entire voxel when any channel is NaN/Inf so single-channel
        // corruption cannot turn volumetric scattering lime-green or seed NaN
        // holes into temporal froxel reprojection.
        curRgb = float3(0.0f, 0.0f, 0.0f);
        dirty = true;
    } else if (any(curRgb < 0.0f) || any(curRgb > 65000.0f)) {
        curRgb = clamp(curRgb, float3(0.0f, 0.0f, 0.0f), float3(65000.0f, 65000.0f, 65000.0f));
        dirty = true;
    }

    // Before radiance is ready, sanitize against the existing conservative cap.
    float maxLuma = 32.0f;
    if ((g_flags & 1u) != 0u && g_constantLevel > 0.0f) {
        maxLuma = min(max(0.0f, g_airCapMultiple * g_constantLevel), 32.0f);
    } else {
        float4 room = g_gridCells[kRoomMean];
        if (IsValidRoomMean(room)) {
            float3 roomRgb = SanitizeRgbOrZero(room.rgb, 20.0f);
            float roomLuma = dot(roomRgb, kRec709Luma);
            float dirLuma = roomLuma;
            [branch]
            if (g_gridCells[kProbeValidity].w == 1.0f) {
                uint2 q = min(uint2((float2(tid.xy) + 0.5f) / float2(volW, volH) * float2(kProbeW, kProbeH)),
                              uint2(kProbeW - 1u, kProbeH - 1u));
                uint probeIdx = (q.y * kProbeW + q.x) * 3u;
                float3 dirRad = float3(
                    g_probeField[probeIdx + 0u].w,
                    g_probeField[probeIdx + 1u].w,
                    g_probeField[probeIdx + 2u].w);
                dirLuma = HasBadFloat3(dirRad)
                    ? roomLuma
                    : dot(SanitizeRgbOrZero(dirRad, 20.0f), kRec709Luma);
            }
            // Never early-return when roomLuma is 0 on dark/night/title-card frames:
            // a dark room must clamp unclamped sky scattering down toward 0.
            float farFrac = float(tid.z) / max(float(volD), 1.0f);
            maxLuma = min(max(0.0f, g_airCapMultiple * lerp(roomLuma, dirLuma, farFrac)), 32.0f);
        }
    }

    float curLuma = dot(curRgb, kRec709Luma);
    if (!IsNonNegFiniteFloat(curLuma)) {
        curRgb = float3(0.0f, 0.0f, 0.0f);
        dirty = true;
    } else if (curLuma > maxLuma) {
        curRgb = (maxLuma > 0.0f && curLuma > 1e-9f)
            ? (curRgb * (maxLuma / curLuma))
            : float3(0.0f, 0.0f, 0.0f);
        dirty = true;
    }
    if (dirty) {
        g_airVolume[tid] = curRgb;
    }
}
)hlsl";

HRESULT BuildAmbientRootSignature(
    ID3D12Device* device,
    bool withDepthSrv,
    ComPtr<ID3D12RootSignature>& outRootSig) noexcept
{
    const auto& ser = translated_detail::GetSystemD3D12Serialize();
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
    const auto& comp = translated_detail::GetSystemD3DCompiler();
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
        D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_IEEE_STRICTNESS,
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

uint32_t DivRoundUp(uint32_t value, uint32_t divisor) noexcept
{
    return (value + divisor - 1u) / divisor;
}

} // namespace

ScarlettTranslatedAmbientPass::ScarlettTranslatedAmbientPass(ID3D12Device* device) noexcept
    : device_(device)
{
}

bool ScarlettTranslatedAmbientPass::ShouldRunForBvhState(bool bvhEnabled) noexcept
{
    const auto& cfg = GetAmbientEnvConfig();
    switch (cfg.mode) {
    case EnvMode::Off:
        return false;
    case EnvMode::AutoEstimate:
    case EnvMode::AutoConstant:
        return !bvhEnabled;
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
    snap.matchedPso = c.matchedPso.load(std::memory_order_relaxed);
    snap.dispatchesSeen = c.dispatchesSeen.load(std::memory_order_relaxed);
    snap.indirectSeen = c.indirectSeen.load(std::memory_order_relaxed);
    snap.resolveFail = c.resolveFail.load(std::memory_order_relaxed);
    snap.shapeFail = c.shapeFail.load(std::memory_order_relaxed);
    snap.leftOutRtResolvePso = c.leftOutRtResolvePso.load(std::memory_order_relaxed);
    snap.leftOutActivateRaysPso = c.leftOutActivateRaysPso.load(std::memory_order_relaxed);
    snap.leftOutDispatches = c.leftOutDispatches.load(std::memory_order_relaxed);
    snap.active = c.active.load(std::memory_order_relaxed);
    return snap;
}

void ScarlettTranslatedAmbientPass::NoteMatchedPso(Role role) noexcept
{
    if (role != Role::None) {
        TelemetryCounters().matchedPso.fetch_add(1ull, std::memory_order_relaxed);
    }
}

void ScarlettTranslatedAmbientPass::NoteDispatchSeen(bool isIndirect) noexcept
{
    auto& c = TelemetryCounters();
    c.dispatchesSeen.fetch_add(1ull, std::memory_order_relaxed);
    if (isIndirect) {
        c.indirectSeen.fetch_add(1ull, std::memory_order_relaxed);
    }
}

void ScarlettTranslatedAmbientPass::NoteResolveFail() noexcept
{
    TelemetryCounters().resolveFail.fetch_add(1ull, std::memory_order_relaxed);
}

void ScarlettTranslatedAmbientPass::NoteShapeFail() noexcept
{
    TelemetryCounters().shapeFail.fetch_add(1ull, std::memory_order_relaxed);
}

void ScarlettTranslatedAmbientPass::NoteLeftOutPso(
    translated_shader_cache::LeftOutComputeFamily family) noexcept
{
    auto& c = TelemetryCounters();
    if (family == translated_shader_cache::LeftOutComputeFamily::RaytracingResolve) {
        c.leftOutRtResolvePso.fetch_add(1ull, std::memory_order_relaxed);
    } else if (family == translated_shader_cache::LeftOutComputeFamily::ScreenProbesActivateRays) {
        c.leftOutActivateRaysPso.fetch_add(1ull, std::memory_order_relaxed);
    }
}

void ScarlettTranslatedAmbientPass::NoteLeftOutDispatch() noexcept
{
    TelemetryCounters().leftOutDispatches.fetch_add(1ull, std::memory_order_relaxed);
}

HRESULT ScarlettTranslatedAmbientPass::EnsureInitialized() noexcept
{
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
    if (FAILED(hr)) {
        rootNoDepth_.Reset();
        rootWithDepth_.Reset();
        psoDownsample_.Reset();
        psoTemporalMean_.Reset();
        psoProjectGrid_.Reset();
        psoAccumulateProbes_.Reset();
        psoApplyDiffuse_.Reset();
        psoClampAir_.Reset();
    }
    initStatus_ = hr;
    return initStatus_;
}

HRESULT ScarlettTranslatedAmbientPass::AcquireHistory(
    ComPtr<ID3D12Resource>& grid,
    ComPtr<ID3D12Resource>& probes) noexcept
{
    std::lock_guard<std::mutex> lock(initMutex_);
    const HRESULT initHr = EnsureInitialized();
    if (FAILED(initHr)) {
        return initHr;
    }
    if (!gridBuffer_) {
        HRESULT hr = translated_detail::CreateDefaultBuffer(device_.Get(), kGridBufferBytes, true, grid);
        if (SUCCEEDED(hr)) {
            hr = translated_detail::CreateDefaultBuffer(device_.Get(), kProbeBufferBytes, true, probes);
        }
        if (FAILED(hr)) {
            return hr;
        }

        // Seed the room mean and probe validity together before publishing this
        // buffer pair. The private uploader completes independently of any
        // title command list, including lists that are discarded before submit.
        const auto uploader = ScarlettUmaUploader::Create(device_.Get());
        if (!uploader) {
            return E_OUTOFMEMORY;
        }
        constexpr std::array<uint32_t, 8u> emptyHistory{};
        hr = uploader->UploadBufferNow(
            *grid.Get(), emptyHistory.data(), sizeof(emptyHistory), kHistoryOffset,
            D3D12_RESOURCE_STATE_COMMON, /*skipIfAllZero=*/false);
        if (hr != S_OK) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        (void)grid->SetName(L"ScarlettAmbient_RadianceGrid");
        (void)probes->SetName(L"ScarlettAmbient_ProbeField");
        gridBuffer_ = grid;
        probeBuffer_ = probes;
    } else {
        grid = gridBuffer_;
        probes = probeBuffer_;
    }
    return S_OK;
}

void ScarlettTranslatedAmbientPass::InvalidateHistory() noexcept
{
    std::lock_guard<std::mutex> lock(initMutex_);
    gridBuffer_.Reset();
    probeBuffer_.Reset();
}

bool ScarlettTranslatedAmbientPass::RecordAfterDispatch(
    ID3D12GraphicsCommandList* cmdList,
    Role role,
    const Views& views,
    bool bvhEnabled,
    RetainObjectFn retainFn,
    void* retainCtx) noexcept
{
    if (!cmdList || !retainFn || role == Role::None || views.imageHandle.ptr == 0ull ||
        views.width == 0u || views.height == 0u) {
        return false;
    }

    const bool activeNow = ShouldRunForBvhState(bvhEnabled);
    auto& tel = TelemetryCounters();
    tel.active.store(activeNow, std::memory_order_relaxed);
    if (!activeNow) {
        return false;
    }

    const auto& cfg = GetAmbientEnvConfig();
    const bool constantMode =
        (cfg.mode == EnvMode::AutoConstant || cfg.mode == EnvMode::ForceConstant);
    if (role == Role::VolumetricInscattering) {
        if (cfg.airCapMultiple <= 0.0f || views.depthSlices == 0u) {
            return false;
        }
    } else if (role == Role::ScreenProbesResolve) {
        if (views.depthHandle.ptr == 0ull) {
            return false;
        }
    }

    ComPtr<ID3D12Resource> grid;
    ComPtr<ID3D12Resource> probes;
    if (FAILED(AcquireHistory(grid, probes))) {
        return false;
    }

    auto retain = [&](IUnknown* obj) noexcept -> bool {
        return retainFn(retainCtx, obj);
    };
    if (!retain(grid.Get()) || !retain(probes.Get())) {
        return false;
    }

    AmbientRootConstants rc{};
    rc.estimateScale = (std::min)(cfg.estimateScale, 1.0f);
    rc.creaseStrength = cfg.creaseStrength;
    rc.creaseRadiusM = cfg.creaseRadiusM;
    rc.nearPlane = 0.1f;
    rc.tanHalfFovY = 0.45f;
    rc.temporalAlpha = 0.04f;
    rc.airCapMultiple = (std::min)(cfg.airCapMultiple, 2.0f);
    rc.width = views.width;
    rc.height = views.height;
    rc.depth = views.depthSlices;
    rc.flags = constantMode ? kAmbientFlagConstantMode : 0u;
    rc.constantLevel = cfg.constantLevel;

    const D3D12_GPU_VIRTUAL_ADDRESS gridVa = grid->GetGPUVirtualAddress();
    const D3D12_GPU_VIRTUAL_ADDRESS probeVa = probes->GetGPUVirtualAddress();

    if (role == Role::ScreenSpaceRadiance) {
        if (!retain(rootNoDepth_.Get()) || !retain(psoDownsample_.Get()) || !retain(psoTemporalMean_.Get())) {
            return false;
        }
        translated_detail::EmitUavBarrier(cmdList);
        cmdList->SetComputeRootSignature(rootNoDepth_.Get());
        cmdList->SetComputeRoot32BitConstants(0u, 12u, &rc, 0u);
        cmdList->SetComputeRootDescriptorTable(1u, views.imageHandle);
        cmdList->SetComputeRootUnorderedAccessView(2u, gridVa);
        cmdList->SetComputeRootUnorderedAccessView(3u, probeVa);

        cmdList->SetPipelineState(psoDownsample_.Get());
        cmdList->Dispatch(kGridW / 8u, kGridH / 4u, 1u);
        translated_detail::EmitUavBarrier(cmdList, grid.Get());

        cmdList->SetPipelineState(psoTemporalMean_.Get());
        cmdList->Dispatch(1u, 1u, 1u);
        translated_detail::EmitUavBarrier(cmdList, grid.Get());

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
        translated_detail::EmitUavBarrier(cmdList);
        cmdList->SetComputeRootSignature(rootWithDepth_.Get());
        cmdList->SetComputeRoot32BitConstants(0u, 12u, &rc, 0u);
        cmdList->SetComputeRootDescriptorTable(1u, views.depthHandle);
        cmdList->SetComputeRootDescriptorTable(2u, views.imageHandle);
        cmdList->SetComputeRootUnorderedAccessView(3u, gridVa);
        cmdList->SetComputeRootUnorderedAccessView(4u, probeVa);

        if (!constantMode) {
            cmdList->SetPipelineState(psoProjectGrid_.Get());
            cmdList->Dispatch(kGridW / 8u, kGridH / 4u, 1u);
            translated_detail::EmitUavBarrier(cmdList, grid.Get());

            cmdList->SetPipelineState(psoAccumulateProbes_.Get());
            cmdList->Dispatch(kProbeW / 8u, kProbeH / 2u, 1u);
            // Order the probe payload and the validity marker in the grid.
            translated_detail::EmitUavBarrier(cmdList);
        }

        cmdList->SetPipelineState(psoApplyDiffuse_.Get());
        cmdList->Dispatch(DivRoundUp(views.width, 8u), DivRoundUp(views.height, 8u), 1u);
        translated_detail::EmitUavBarrier(cmdList);

        tel.resolve.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }

    if (role == Role::VolumetricInscattering) {
        if (!retain(rootNoDepth_.Get()) || !retain(psoClampAir_.Get())) {
            return false;
        }
        translated_detail::EmitUavBarrier(cmdList);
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
        translated_detail::EmitUavBarrier(cmdList);

        tel.air.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }

    return false;
}

} // namespace pc_compat
