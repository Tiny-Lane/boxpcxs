#pragma once

namespace pc_compat::compute_detail::rdna {

// IMAGE_BVH_INTERSECT_RAY, resource-relative pointers, sorted boxes and
// barycentric triangle results. The emitter validates the descriptor mode.
// A rejected address or node must take the caller's register-fault path.
inline constexpr char kBvhSource[]=R"(
void guestBoxOrder(inout float4 entry, inout uint4 children, uint a, uint b)
{
    if (entry[b]<entry[a]) {
        float t=entry[a]; entry[a]=entry[b]; entry[b]=t;
        uint p=children[a]; children[a]=children[b]; children[b]=p;
    }
}

// Parallel rays need a finite reciprocal even when the origin lies on
// the slab. Match max(x,-FLT_MAX) then min(x,FLT_MAX), including NaN.
float guestBoxInverse(float x)
{
    uint bits=asuint(x), magnitude=bits&0x7fffffffu;
    if (magnitude>0x7f800000u) return asfloat(0xff7fffffu);
    return asfloat((bits&0x80000000u)|min(magnitude,0x7f7fffffu));
}

// Woop, Benthin and Wald's ray-space projection. Use the supplied
// reciprocal and separate products so shared edges agree in both faces.
float3 guestProjectVertex(float3 vertex, float3 origin, uint3 axes, float3 shear)
{
    precise float3 p=vertex-origin;
    precise float3 scaled=shear*p[axes.z];
    precise float2 xy=float2(p[axes.x],p[axes.y])-scaled.xy;
    return float3(xy,scaled.z);
}

bool guestNodeChecked(ByteAddressBuffer nodes, uint pointer, float extent,
                      float3 origin, float3 direction, float3 inverse, out uint4 result)
{
    result=0x7fc00000u;
    uint kind=pointer&7u;
    // Instance/procedural nodes have no established four-word result.
    // Check the 8-byte pointer units before shifting to a byte address.
    [branch] if (kind>=6u || pointer>0x1fffffffu) return false;
    uint base=(pointer>>3u)<<6u;
    uint size;
    nodes.GetDimensions(size);
    // All accessed words lie in [base,base+required). The last 16 bytes
    // of a full-precision box node are padding, never part of a load.
    uint required=kind==5u ? 112u : 64u;
    [branch] if (size<required || base>size-required) return false;

    [branch] if (kind>=4u) {
        uint4 children=nodes.Load4(base);
        float4 entry;
        float3 inv=float3(guestBoxInverse(inverse.x),guestBoxInverse(inverse.y),
                          guestBoxInverse(inverse.z));
        [unroll] for (uint i=0u;i<4u;++i) {
            float3 lower,upper;
            [branch] if (kind==4u) {
                // Six packed halves, in min.xyz, max.xyz order.
                uint3 bounds=nodes.Load3(base+16u+12u*i);
                lower=f16tof32(uint3(bounds.x,bounds.x>>16u,bounds.y));
                upper=f16tof32(uint3(bounds.y>>16u,bounds.z,bounds.z>>16u));
            } else {
                lower=asfloat(nodes.Load3(base+16u+24u*i));
                upper=asfloat(nodes.Load3(base+28u+24u*i));
            }
            precise float3 a=(lower-origin)*inv;
            precise float3 b=(upper-origin)*inv;
            precise float3 nearT=min(a,b), farT=max(a,b);
            precise float enter=max(max(nearT.x,nearT.y),nearT.z);
            precise float leave=min(min(farT.x,farT.y),farT.z);
            // NaN in min.x disables a child. Negative entry distances
            // are retained for sorting rays that originate inside boxes.
            bool enabled=(asuint(lower.x)&0x7fffffffu)<=0x7f800000u;
            bool hit=enabled && leave>=max(enter,0.0f) && enter<extent;
            entry[i]=hit ? enter : asfloat(0x7f800000u);
            if (!hit) children[i]=0xffffffffu;
        }
        guestBoxOrder(entry,children,0u,1u);
        guestBoxOrder(entry,children,2u,3u);
        guestBoxOrder(entry,children,0u,2u);
        guestBoxOrder(entry,children,1u,3u);
        guestBoxOrder(entry,children,1u,2u);
        result=children;
        return true;
    }

    // Each triangle selects three of five float3 records. Its control
    // byte names the two barycentric vertices in that local triple.
    uint control=nodes.Load(base+60u)>>(kind*8u);
    uint iVertex=control&3u, jVertex=(control>>2u)&3u;
    [branch] if (iVertex>=3u || jVertex>=3u || iVertex==jVertex) return false;
    uint mapBits=kind==0u ? 0x210u : kind==1u ? 0x231u : kind==2u ? 0x432u : 0x042u;
    uint3 slots=uint3(3u-iVertex-jVertex,iVertex,jVertex);
    uint3 offsets=12u*((uint3(mapBits,mapBits,mapBits)>>(slots*4u))&15u);
    // The highest record starts at byte 48 and ends just before control.
    float3 va=asfloat(nodes.Load3(base+offsets.x));
    float3 vb=asfloat(nodes.Load3(base+offsets.y));
    float3 vc=asfloat(nodes.Load3(base+offsets.z));

    float3 d=abs(direction);
    uint z=d.x>=d.y && d.x>=d.z ? 0u : d.y>=d.z ? 1u : 2u;
    uint3 axes=uint3((z+1u)%3u,(z+2u)%3u,z);
    if (direction[z]<0.0f) axes.xy=axes.yx;
    precise float3 shear=float3(direction[axes.x],direction[axes.y],1.0f)*inverse[z];
    precise float3 a=guestProjectVertex(va,origin,axes,shear);
    precise float3 b=guestProjectVertex(vb,origin,axes,shear);
    precise float3 c=guestProjectVertex(vc,origin,axes,shear);
    precise float u=c.x*b.y-c.y*b.x;
    precise float v=a.x*c.y-a.y*c.x;
    precise float w=b.x*a.y-b.y*a.x;
    precise float det=u+(v+w);
    precise float t=(u*a.z+v*b.z)+w*c.z;
    // Include shared edges. The traversal shader divides by det and
    // compares the distance to its own extent after the triangle test.
    bool inside=(u>=0.0f && v>=0.0f && w>=0.0f) || (u<=0.0f && v<=0.0f && w<=0.0f);
    bool ahead=(det>0.0f && t>=0.0f) || (det<0.0f && t<=0.0f);
    result=inside && ahead ? asuint(float4(t,det,v,w)) : uint4(0x7f800000u,0x3f800000u,0u,0u);
    return true;
}
)";

} // namespace pc_compat::compute_detail::rdna
