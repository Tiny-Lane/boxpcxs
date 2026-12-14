#pragma once

#include "native_compute_fixture.h"
#include <algorithm>
#include <utility>

namespace pc_compat::test_fixtures {

// v2 is an offset of (-1,-2) in the selected mip. v3:v4 contain XY.
// The output aliases both Y and LOD, so all four taps must be captured
// before any destination is published. A NOP pads the consecutive form.
inline std::vector<uint8_t> MipGatherShader(bool border, uint32_t op, uint32_t nsa=0x7e000000,
                                           uint32_t level=0x3f400000, UINT address=UINT_MAX,
                                           bool followSample=false)
{
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000020,
        0xb0000000u|(address!=UINT_MAX ? address : border ? 0x1b6u : 0x92u),
        0xbe8103ff,0x100000,0xbe8203ff,0x04000000,0xbe830380,
        0x7e0402ff,0x3e3f,0x7e060d00,0x7e080d01,0x060606f2,0x060808f2,
        0x0e0606ff,0x3e800000,0x0e0808ff,0x3e800000,0x7e0a02ff,level,
        0xbf8cc07f,op,(op&0x400000) ? 0x00020402u : 0x00020403u,nsa,
        0xbf8c3f70,followSample ? 0xf09c0108u : 0xbf800000u,
        followSample ? 0x00020403u : 0xbf800000u,0xbf8c3f70,0xf0201f08,0x00040400,0xbf810000
    };
    return TwoViewShader(words,4,true,true);
}

template<class Create, class Readback>
bool CheckNativeMipGather(const Create& create, const Readback& sampleReadback, ID3D12Resource* pixels,
                          void*& mapped, const uint32_t* canaries, bool border=false)
{
    // DMASK must name just one component. NSA carries exactly three
    // additional register bytes with an offset, including an initialized LOD.
    if (create(MipGatherShader(border,0xf1100308))!=DXGI_ERROR_UNSUPPORTED ||
        create(MipGatherShader(border,0xf150010a,0x01050304))!=DXGI_ERROR_UNSUPPORTED ||
        create(MipGatherShader(border,0xf150010a,0x00080304))!=DXGI_ERROR_UNSUPPORTED) return false;
    const auto read=[&](std::vector<uint8_t> shader, int mip, int channel, bool offset, bool transpose) {
        if (FAILED(create(std::move(shader))) || !sampleReadback(1)) return false;
        const auto texel=[&](int x, int y) {
            const int last=mip ? 1 : 3;
            if (border && (x<0 || y<0 || x>last || y>last)) return 0u;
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
    // Only the unused W axis can be stripped on a 2D LZ gather.
    // A different U or a filtered sample reusing the tuple must fail.
    const UINT xy=border ? 0x36u : 0x12u;
    if (create(MipGatherShader(border,0xf11c0108,0x7e000000,0,xy^1u))!=DXGI_ERROR_UNSUPPORTED ||
        create(MipGatherShader(border,0xf11c0108,0x7e000000,0,xy,true))!=DXGI_ERROR_UNSUPPORTED)
        return false;
    // 0.75 rounds up to level 1. A tie at 0.5 rounds to level 0.
    return read(MipGatherShader(border,0xf11c0108,0x7e000000,0,xy),0,0,false,false) &&
           read(MipGatherShader(border,0xf1100108),1,0,false,false) &&
           read(MipGatherShader(border,0xf1500408),1,2,true,false) &&
           read(MipGatherShader(border,0xf150020a,0x00050304,0x3f000000),0,1,true,true);
}

} // namespace pc_compat::test_fixtures
