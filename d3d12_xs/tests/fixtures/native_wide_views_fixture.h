#pragma once

#include "native_compute_fixture.h"

namespace pc_compat::test_fixtures {

// Two table pointers address 33 views. Each input descriptor replaces
// s12:15 after its first word has contributed to the sum. The output is
// view 32, which also tests the boundary with direct-heap register tags.
inline std::vector<uint8_t> NativeWideViews(UINT reflected=32, UINT last=31,
                                            UINT finalRegister=38, UINT constant=9)
{
    constexpr UINT inputs=32, views=inputs+1, bindings=views+1;
    constexpr UINT layout=256, used=layout+20*bindings, code=used+20*bindings;
    std::vector<UINT> words{
        0xbe880305,0xbe890380,0xbe850380, // s8:9 = output table, s4:5 = input table
        0xf4080404,0xfa000000,0xbf8cc07f,0x7e000280
    };
    for (UINT i=0;i<inputs;++i) {
        words.insert(words.end(),{
            0xf4080302,0xfa000000u+32*i,0xbf8cc07f,
            0xf4200606,0xfa000000,0xbf8cc07f,0x4a000018
        });
    }
    // Return the last root DWORD next to the sum. Its physical position
    // stays fixed even if the shader's logical register names change.
    words.insert(words.end(),{0x7e020217,0xe0740000,0x80040000,0xbf810000});
    const UINT bytes=static_cast<UINT>(words.size()*sizeof(UINT));
    std::vector<UINT> raw((16+code+bytes)/4);
    raw[0]=0x4d535346;
    raw[1]=0x101;
    raw[2]=code+bytes;
    auto* p=raw.data()+4;
    p[0]=6;
    for (UINT i=2;i<24;++i) p[i]=0xdeadbeef;
    p[24]=112;
    auto* r=p+28;
    r[0]=code;
    r[2]=bytes;
    r[10]=layout;
    r[12]=used;
    r[14]=r[15]=bindings;
    r[20]=7;
    r[30]=48;
    r[31]=r[32]=r[33]=1;
    UINT psv[18+6*bindings]{
        0x30565350,64+bindings*24,52,0,0,0,0,0,UINT32_MAX,5,0,0,1,1,1,0,reflected+2,24
    };
    for (UINT i=0;i<views;++i) {
        const bool output=i==inputs;
        const UINT key=output ? 0x105u : 4u, reg=output ? 6u : i==inputs-1 ? finalRegister : 7u+i;
        const UINT offset=output ? 0 : 8*(i==inputs-1 ? last : i);
        const UINT range[]{3,offset,1,reg,key};
        const UINT access[]{output ? 0x303u : 0x300u,offset,reg,16,(key<<8)|4u};
        const UINT reflection[]{output ? 8u : 5u,3,reg,reg,12,0};
        std::memcpy(p+layout/4+i*5,range,sizeof(range));
        std::memcpy(p+used/4+i*5,access,sizeof(access));
        std::memcpy(psv+18+i*6,reflection,sizeof(reflection));
    }
    const UINT range[]{0,0,4,constant,0x214}, access[]{2,0,constant,0,0x21404};
    const UINT reflection[]{2,0,constant,constant,13,0};
    std::memcpy(p+layout/4+views*5,range,sizeof(range));
    std::memcpy(p+used/4+views*5,access,sizeof(access));
    std::memcpy(psv+18+views*6,reflection,sizeof(reflection));
    std::memcpy(p+code/4,words.data(),bytes);
    return AttachComputePsv(PackNativeShader(raw,5),psv);
}

} // namespace pc_compat::test_fixtures
