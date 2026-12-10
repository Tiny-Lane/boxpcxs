cbuffer Params : register(b0)
{
    uint gRenderW;
    uint gRenderH;
    uint gOutputW;
    uint gOutputH;
    float gSharpness;
    uint gEnableSharpening;
    uint gSrcTexW;
    uint gSrcTexH;
};

Texture2D<float4> gInput : register(t0);
RWTexture2D<float4> gOutput : register(u0);
SamplerState gLinearClamp : register(s0);

float4 SampleClampedBilinear(float2 uv, float2 invTex, float2 minUv, float2 maxUv)
{
    float2 texUv = clamp(uv * float2(float(gRenderW), float(gRenderH)) * invTex, minUv, maxUv);
    return gInput.SampleLevel(gLinearClamp, texUv, 0.0);
}

[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= gOutputW || tid.y >= gOutputH) {
        return;
    }
    float2 invOut = float2(1.0 / max(1.0, float(gOutputW)), 1.0 / max(1.0, float(gOutputH)));
    float2 uv = (float2(tid.xy) + 0.5) * invOut;
    float2 invTex = float2(1.0 / max(1.0, float(gSrcTexW)), 1.0 / max(1.0, float(gSrcTexH)));
    float2 minUv = 0.5 * invTex;
    float2 maxUv = max(minUv, (float2(float(gRenderW), float(gRenderH)) - 0.5) * invTex);
    float4 center = SampleClampedBilinear(uv, invTex, minUv, maxUv);
    if (gEnableSharpening != 0u && gSharpness > 0.001) {
        float2 texel = float2(1.0 / max(1.0, float(gRenderW)), 1.0 / max(1.0, float(gRenderH)));
        float4 n = SampleClampedBilinear(uv + float2(0.0, -texel.y), invTex, minUv, maxUv);
        float4 s = SampleClampedBilinear(uv + float2(0.0,  texel.y), invTex, minUv, maxUv);
        float4 w = SampleClampedBilinear(uv + float2(-texel.x, 0.0), invTex, minUv, maxUv);
        float4 e = SampleClampedBilinear(uv + float2( texel.x, 0.0), invTex, minUv, maxUv);
        float4 blur = 0.25 * (n + s + w + e);
        float4 mn = min(center, min(min(n, s), min(w, e)));
        float4 mx = max(center, max(max(n, s), max(w, e)));
        float4 sharpened = center + (center - blur) * (gSharpness * 0.65);
        center = clamp(sharpened, mn, mx);
    }
    // Inspect the exponent so FXC's fast-math assumptions cannot elide the check.
    bool4 finite = (asuint(center) & 0x7f800000u) != 0x7f800000u;
    center = float4(
        finite.r ? max(center.r, 0.0) : 0.0,
        finite.g ? max(center.g, 0.0) : 0.0,
        finite.b ? max(center.b, 0.0) : 0.0,
        finite.a ? saturate(center.a) : 1.0);
    gOutput[tid.xy] = center;
}
