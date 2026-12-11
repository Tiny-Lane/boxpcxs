#pragma once

namespace pc_compat::hwrt {

// Reads the native geometry after its address fixups and before the DXR build.
// The RayQuery consumer sees the post-geometry-transform BLAS object space.
inline constexpr char kTriangleSnapshotHlsl[] = R"hlsl(
cbuffer Params : register(b0)
{
    uint g_primitiveCount;
    uint g_triangleBase;
    uint g_format;
    uint g_vertexStride;
    uint g_vertexBias;
    uint g_indexBytes;
    uint g_indexBias;
    uint g_hasTransform;
};
ByteAddressBuffer g_vertices : register(t0);
ByteAddressBuffer g_indices : register(t1);
ByteAddressBuffer g_transform : register(t2);
RWByteAddressBuffer g_triangles : register(u0);

uint LoadByte(uint at)
{
    return (g_vertices.Load(at & ~3u) >> ((at & 3u) * 8u)) & 255u;
}

uint LoadHalf(uint at)
{
    return (g_vertices.Load(at & ~3u) >> ((at & 2u) * 8u)) & 65535u;
}

float Unorm16(uint v) { return float(v) / 65535.0; }
float Snorm16(uint v) { return max(float(int(v << 16u) >> 16) / 32767.0, -1.0); }
float Unorm8(uint v) { return float(v) / 255.0; }
float Snorm8(uint v) { return max(float(int(v << 24u) >> 24) / 127.0, -1.0); }

float3 Position(uint index)
{
    uint at = g_vertexBias + index * g_vertexStride;
    float3 position = float3(0.0, 0.0, 0.0);
    switch (g_format) {
    case 6u: // R32G32B32_FLOAT
        position = asfloat(g_vertices.Load3(at));
        break;
    case 16u: // R32G32_FLOAT
        position.xy = asfloat(g_vertices.Load2(at));
        break;
    case 10u: // R16G16B16A16_FLOAT
        position.z = f16tof32(LoadHalf(at + 4u));
        // The first two components have the same layout as R16G16_FLOAT.
        position.xy = float2(f16tof32(LoadHalf(at)), f16tof32(LoadHalf(at + 2u)));
        break;
    case 34u: // R16G16_FLOAT
        position.xy = float2(f16tof32(LoadHalf(at)), f16tof32(LoadHalf(at + 2u)));
        break;
    case 11u: // R16G16B16A16_UNORM
        position.z = Unorm16(LoadHalf(at + 4u));
        position.xy = float2(Unorm16(LoadHalf(at)), Unorm16(LoadHalf(at + 2u)));
        break;
    case 35u: // R16G16_UNORM
        position.xy = float2(Unorm16(LoadHalf(at)), Unorm16(LoadHalf(at + 2u)));
        break;
    case 13u: // R16G16B16A16_SNORM
        position.z = Snorm16(LoadHalf(at + 4u));
        position.xy = float2(Snorm16(LoadHalf(at)), Snorm16(LoadHalf(at + 2u)));
        break;
    case 37u: // R16G16_SNORM
        position.xy = float2(Snorm16(LoadHalf(at)), Snorm16(LoadHalf(at + 2u)));
        break;
    case 24u: // R10G10B10A2_UNORM
        {
            uint bits = g_vertices.Load(at);
            position = float3(bits & 1023u, (bits >> 10u) & 1023u, (bits >> 20u) & 1023u) / 1023.0;
        }
        break;
    case 28u: // R8G8B8A8_UNORM
        position.z = Unorm8(LoadByte(at + 2u));
        position.xy = float2(Unorm8(LoadByte(at)), Unorm8(LoadByte(at + 1u)));
        break;
    case 49u: // R8G8_UNORM
        position.xy = float2(Unorm8(LoadByte(at)), Unorm8(LoadByte(at + 1u)));
        break;
    case 31u: // R8G8B8A8_SNORM
        position.z = Snorm8(LoadByte(at + 2u));
        position.xy = float2(Snorm8(LoadByte(at)), Snorm8(LoadByte(at + 1u)));
        break;
    case 51u: // R8G8_SNORM
        position.xy = float2(Snorm8(LoadByte(at)), Snorm8(LoadByte(at + 1u)));
        break;
    }
    if (g_hasTransform != 0u) {
        float4 p = float4(position, 1.0);
        position = float3(dot(asfloat(g_transform.Load4(0u)), p),
            dot(asfloat(g_transform.Load4(16u)), p),
            dot(asfloat(g_transform.Load4(32u)), p));
    }
    return position;
}

uint ReadVertexIndex(uint index)
{
    uint result = index;
    if (g_indexBytes != 0u) {
        uint at = g_indexBias + index * g_indexBytes;
        if (g_indexBytes == 4u) {
            result = g_indices.Load(at);
        } else {
            result = (g_indices.Load(at & ~3u) >> ((at & 2u) * 8u)) & 65535u;
        }
    }
    return result;
}

[numthreads(64, 1, 1)]
void TriangleSnapshotMain(uint3 tid : SV_DispatchThreadID)
{
    uint primitive = tid.y * (65535u * 64u) + tid.x;
    if (primitive >= g_primitiveCount) return;
    uint first = primitive * 3u;
    uint at = g_triangleBase + primitive * 36u;
    g_triangles.Store3(at, asuint(Position(ReadVertexIndex(first))));
    g_triangles.Store3(at + 12u, asuint(Position(ReadVertexIndex(first + 1u))));
    g_triangles.Store3(at + 24u, asuint(Position(ReadVertexIndex(first + 2u))));
}
)hlsl";

} // namespace pc_compat::hwrt
