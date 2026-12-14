#pragma once

#include "native_compute_fixture.h"
#include <algorithm>

namespace pc_compat::test_fixtures {

// One pass exercises all three XY forms. NSA uses a constant Y independent
// of v3, the second sample uses consecutive XY and the last overwrites its
// packed A16 address. No instruction supplies an explicit LOD.
inline std::vector<uint8_t> ZeroLodShader(uint32_t op=0xf09c050a, uint32_t nsa=8,
                                          uint32_t arg=0x00020402, uint32_t wait=0xbf8c3f72)
{
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000020,
        0xb0000092,0xbe8103ff,0x100000,0xbe8203ff,0x04000000,0xbe830380,
        0x7e040d00,0x7e060d01,0x060404f0,0x060606f0,
        0x0e0404ff,0x3e800000,0x0e0606ff,0x3e800000,
        0x7e1002ff,0x3ec00000, // v8 = 0.375
        0x7e0e02ff,0x39003600, // v7 = half2(0.375,0.625)
        0xbf8cc07f,op,arg,nsa, // v4:v5 = RB at (x,1)
        0xf09c0208,0x00020602, // v6 = G at (x,y)
        0xf09c0808,0x40020707, // v7 = A at (1,2)
        wait,0x7e080304,       // vmcnt(2) retires both components of the first load
        0xbf8c3f70,0xf0201f08,0x00040400,0xbf810000
    };
    return TwoViewShader(words,4,true,true);
}

template<class Create, class Readback>
bool CheckNativeTexture(const Create& create, const Readback& sampleReadback,
                        ID3D12Resource* pixels, void*& mapped, const uint32_t* canaries)
{
    // An explicit LOD consumes the second NSA byte. LZ cannot use it,
    // and A16 LZ fits in a single word and cannot use NSA at all.
    // Also reject empty masks, undefined Y, VGPR overflow and use of
    // a still-pending result even if the final store waits.
    if (create(ZeroLodShader(0xf09c000a))!=DXGI_ERROR_UNSUPPORTED ||
        FAILED(create(ZeroLodShader(0xf090050a,0x308))) ||
        create(ZeroLodShader(0xf09c050a,0x308))!=DXGI_ERROR_UNSUPPORTED ||
        create(ZeroLodShader(0xf09c050a,8,0x40020402))!=DXGI_ERROR_UNSUPPORTED ||
        create(ZeroLodShader(0xf09c050a,10))!=DXGI_ERROR_UNSUPPORTED ||
        create(ZeroLodShader(0xf09c050a,8,0x0002ff02))!=DXGI_ERROR_UNSUPPORTED ||
        create(ZeroLodShader(0xf09c050a,8,0x00020402,0xbf8c3f73))!=DXGI_ERROR_UNSUPPORTED ||
        FAILED(create(ZeroLodShader())) || !sampleReadback(1)) return false;
    bool exact=true;
    for (UINT y=0;y<8;++y) for (UINT x=0;x<8;++x) {
        const UINT row=64*(std::min)(y,3u), col=4*(std::min)(x,3u);
        const uint32_t expected[]{canaries[64+col],canaries[64+col+2],
                                  canaries[row+col+1],canaries[2*64+4+3]};
        const auto* observed=static_cast<const uint8_t*>(mapped)+256*y+16*x;
        exact &= std::memcmp(observed,expected,sizeof(expected))==0;
    }
    pixels->Unmap(0,nullptr);
    return exact;
}

} // namespace pc_compat::test_fixtures
