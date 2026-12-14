#pragma once

#include "native_compute_fixture.h"

namespace pc_compat::test_fixtures {

template<size_t N>
inline std::vector<uint8_t> PackNativeBufferPair(const UINT (&words)[N], UINT stride, UINT type, UINT shape,
                                            bool rootSrv=false)
{
    constexpr UINT layout=256, used=layout+40, code=used+40;
    std::vector<UINT> raw((16+code+sizeof(words))/4);
    raw[0]=0x4d535346;
    raw[1]=0x101;
    raw[2]=code+sizeof(words);
    auto* p=raw.data()+4;
    p[0]=6;
    for (UINT i=2;i<24;++i) p[i]=0xdeadbeef;
    p[24]=112;
    auto* r=p+28;
    r[0]=code;
    r[2]=sizeof(words);
    r[10]=layout;
    r[12]=used;
    r[14]=r[15]=2;
    r[20]=7;
    r[30]=rootSrv ? 14u : 12u;
    r[31]=r[32]=r[33]=1;
    const UINT bindings[]{
        rootSrv ? 1u : 3u,0,rootSrv ? 2u : 1u,7,4, 3,0,1,6,rootSrv ? 0x106u : 0x105u,
        rootSrv ? 0x100u : 0x300u,0,7,stride,0x404, 0x303,0,6,16,rootSrv ? 0x10604u : 0x10504u
    };
    std::memcpy(p+layout/4,bindings,sizeof(bindings));
    std::memcpy(p+code/4,words,sizeof(words));
    const UINT psv[]{
        0x30565350,112,52,0,0,0,0,0,UINT32_MAX,5,0,0,1,1,1,0,
        2,24, type,3,7,7,shape,0, 8,3,6,6,12,0
    };
    return AttachComputePsv(PackNativeShader(raw,5),psv);
}

// Assemble a RAW descriptor from s4:s5, then read it through both
// SMEM and a byte-indexed VMEM load before writing the two canaries.
inline std::vector<uint8_t> NativeComputeRootSrv(UINT stride=1, UINT control=0x11014facu)
{
    const UINT words[]{
        0xbe8303ff,control,0xbe8203c1,0xbe800304,0x8801ff05,0x00010000,
        0xbe870380,0xf4080403,0xfa000000,0xf4200200,0xfa00000c,0xbf8cc07f,
        0x7e000208,0x7e020284,0xe0301000,0x80000101,0xbf8c3f70,
        0xe0740000,0x80040000,0xbf810000
    };
    return PackNativeBufferPair(words,stride,4,11,true);
}

// The PSV typed SRV has no format in the instruction. BUFFER_LOAD_DWORD
// reads the second element as raw bits. The index is stored alongside it.
inline std::vector<uint8_t> NativeRawBufferRead(UINT stride=4, UINT load=0xe0302000u)
{
    const UINT words[]{
        0xbe880305,0xbe890380,0xbe850380,
        0xf4080302,0xfa000000,0xf4080404,0xfa000000,0xbf8cc07f,
        0x7e020281,load,0x80030001,0xbf8c3f70,
        0xe0740000,0x80040000,0xbf810000
    };
    return PackNativeBufferPair(words,stride,3,10);
}

// S_CSELECT consumes the complete descriptor DWORD, then V_MOV reads
// it again. Only the third DWORD has numeric meaning on a RAW SRV.
inline std::vector<uint8_t> NativeBufferCount(UINT stride, UINT src=14, UINT wait=0xbf8cc07f)
{
    const UINT words[]{
        0xbe880305,0xbe890380,0xbe850380,
        0xf4080302,0xfa000000,0xf4080404,0xfa000000,wait,
        0xbf068080,0x85058000u|src,0x7e000205,0x7e02020e,
        0xe0740000,0x80040000,0xbf810000
    };
    return stride==1 ? PackNativeBufferPair(words,1,4,11) : PackNativeBufferPair(words,stride,5,12);
}

} // namespace pc_compat::test_fixtures
