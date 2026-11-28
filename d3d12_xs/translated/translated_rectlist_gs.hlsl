// Clean-room reference HLSL specification for Xbox Scarlett RECTLIST expansion.
//
// Runtime execution in boxpcxs/d3d12_xs/translated/translated_rectlist.cpp
// synthesizes an equivalent DXIL 1.0 (gs_6_0) container directly from each
// translated vertex shader's OSG1 output signature (and optional PS PSV0
// interpolation modes) with zero external compiler DLL dependencies.
//
// Semantics (3 input vertices -> 4-vertex TriangleStrip = 2 triangles):
//   1. Project clip-space SV_Position to 2D NDC using safeW = (w == 0) ? 1 : w.
//   2. Pick right-angle corner c = argmin_k dot(q[(k+1)%3] - q[k], q[(k+2)%3] - q[k])
//      with deterministic tie-break 0 < 1 < 2.
//   3. Form cyclic (even) permutation (c, a, b) = (c, (c+1)%3, (c+2)%3) so
//      winding of Tri 0 (vc, va, vb) and Tri 1 (va, v3, vb) matches (v0, v1, v2).
//   4. Synthesize 4th vertex v3 = va + vb - vc for SV_Position and all
//      interpolated float attributes.
//   5. Broadcast provoking vertex v[0] to all 4 strip vertices for integer
//      (uint/int), RT/VP array index, and nointerpolation attributes.

struct RectVertex {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

[maxvertexcount(4)]
void main(triangle RectVertex inp[3], inout TriangleStream<RectVertex> triStream)
{
    float w0 = (inp[0].pos.w == 0.0f) ? 1.0f : inp[0].pos.w;
    float w1 = (inp[1].pos.w == 0.0f) ? 1.0f : inp[1].pos.w;
    float w2 = (inp[2].pos.w == 0.0f) ? 1.0f : inp[2].pos.w;

    float2 q0 = inp[0].pos.xy / w0;
    float2 q1 = inp[1].pos.xy / w1;
    float2 q2 = inp[2].pos.xy / w2;

    float d0 = dot(q1 - q0, q2 - q0);
    float d1 = dot(q2 - q1, q0 - q1);
    float d2 = dot(q0 - q2, q1 - q2);

    bool c1 = (d1 < d0) && (d1 <= d2);
    bool c2 = (d2 < d0) && (d2 < d1);

    RectVertex vc = inp[0];
    RectVertex va = inp[1];
    RectVertex vb = inp[2];
    if (c1) {
        vc = inp[1];
        va = inp[2];
        vb = inp[0];
    } else if (c2) {
        vc = inp[2];
        va = inp[0];
        vb = inp[1];
    }

    RectVertex v3;
    v3.pos = (va.pos + vb.pos) - vc.pos;
    v3.uv  = (va.uv  + vb.uv)  - vc.uv;

    triStream.Append(vc);
    triStream.Append(va);
    triStream.Append(vb);
    triStream.Append(v3);
    triStream.RestartStrip();
}
