#pragma once

#include "native_compute_fixture.h"
#include <algorithm>

namespace pc_compat::test_fixtures {

// Explicit-LOD gather through an eight-word resource-heap descriptor in
// s24. The table descriptor in s8 is sampled once into v11 only to access
// the reflected Texture2D view; the heap load then overwrites v12, which
// carries slot<<5 through READFIRSTLANE into the SMEM scalar operand.
// v2 is a signed (-1,-2) offset, v3:v4 are XY in [0,1), and v5 is the
// level. The output aliases Y and the level through the store in v4:v7,
// so all four taps must be captured before any destination is published.
// A NOP pads the consecutive form when NSA is zero.
inline std::vector<uint8_t> HeapGatherShader(uint32_t slot, uint32_t op,
                                             uint32_t nsa=0x7e000000,
                                             uint32_t level=0x3f400000,
                                             uint32_t wait=0xbf8cc07f)
{
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000020,
        0xb0000092,0xbe8103ff,0x100000,0xbe8203ff,0x04000000,0xbe830380,
        0x7e0402ff,0x3e3f,0x7e060d00,0x7e080d01,0x060606f2,0x060808f2,
        0x0e0606ff,0x3e800000,0x0e0808ff,0x3e800000,0x7e0a02ff,level,
        0xbf8cc07f,
        0x7e1002ff,0x3ec00000,0x7e1202ff,0x3f200000,
        0xf09c0108,0x00020b08,
        0xbe870380,0x7e1802ff,slot<<5,0x7e30050c,0xf40c0603,0x30000000,
        wait,op,(op&0x400000) ? 0x00060402u : 0x00060403u,nsa,
        0xbf8c3f70,0xf0201f08,0x00040400,0xbf810000
    };
    return TwoViewShader(words,4,true,true,false,2,0,true);
}

template<class Create, class Readback>
bool CheckNativeHeapGather(const Create& create, const Readback& sampleReadback, ID3D12Resource* pixels,
                           void*& mapped, const uint32_t* canaries, uint32_t slot)
{
    // DMASK must name just one component. NSA carries exactly three
    // additional register bytes with an offset, including an initialized
    // level. A missing wait leaves the heap descriptor pending.
    if (create(HeapGatherShader(slot,0xf1100308))!=DXGI_ERROR_UNSUPPORTED ||
        create(HeapGatherShader(slot,0xf150010a,0x01050304))!=DXGI_ERROR_UNSUPPORTED ||
        create(HeapGatherShader(slot,0xf1100108,0x7e000000,0x3f400000,0xbf800000))!=DXGI_ERROR_UNSUPPORTED) return false;
    const auto read=[&](std::vector<uint8_t> shader, int mip, int channel, bool offset, bool transpose) {
        if (FAILED(create(std::move(shader))) || !sampleReadback(1)) return false;
        const auto texel=[&](int x, int y) {
            const int last=mip ? 1 : 3;
            // The 2x2 upload starts at byte 1024. Both levels have 256-byte rows.
            return canaries[256*mip+64*std::clamp(y,0,last)+4*std::clamp(x,0,last)+channel];
        };
        bool exact=true;
        for (int y=0;y<8;++y) for (int x=0;x<8;++x) {
            const int u=((transpose ? y : x)>>mip)-(offset ? 1 : 0);
            const int v=((transpose ? x : y)>>mip)-(offset ? 2 : 0);
            const uint32_t expected[]{texel(u,v+1),texel(u+1,v+1),texel(u+1,v),texel(u,v)};
            const auto* observed=static_cast<const uint8_t*>(mapped)+256*y+16*x;
            exact &= std::memcmp(observed,expected,sizeof(expected))==0;
        }
        pixels->Unmap(0,nullptr);
        return exact;
    };
    // 0.75 rounds up to level 1. A tie at 0.5 rounds to level 0. Each
    // read selects a different channel, so the four tap values in every
    // output texel must remain distinct and in GFX10 order.
    return read(HeapGatherShader(slot,0xf1100108),1,0,false,false) &&
           read(HeapGatherShader(slot,0xf1500408),1,2,true,false) &&
           read(HeapGatherShader(slot,0xf150020a,0x00050304,0x3f000000),0,1,true,true);
}

} // namespace pc_compat::test_fixtures
