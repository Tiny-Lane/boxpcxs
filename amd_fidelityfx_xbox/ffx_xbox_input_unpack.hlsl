cbuffer Params : register(b0)
{
    uint gWidth;
    uint gHeight;
};
#if defined(PACKED_HDR)
Texture2D<uint> gInput : register(t0);
RWTexture2D<float4> gOutput : register(u0);
#else
Texture2D<float> gInput : register(t0);
RWTexture2D<float> gOutput : register(u0);
#endif

[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= gWidth || tid.y >= gHeight)
        return;
#if defined(PACKED_HDR)
    const uint packed = gInput.Load(int3(tid.xy, 0));
    const uint3 mantissa = (packed.xxx >> uint3(0, 9, 18)) & 511u;
    const float scale = exp2(float(packed >> 27) - 24.0);
    gOutput[tid.xy] = float4(float3(mantissa) * scale, 1.0);
#else
    gOutput[tid.xy] = gInput.Load(int3(tid.xy, 0));
#endif
}
