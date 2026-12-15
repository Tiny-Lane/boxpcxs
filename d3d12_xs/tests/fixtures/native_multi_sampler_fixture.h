#pragma once

#include "native_compute_fixture.h"
#include <algorithm>

namespace pc_compat::test_fixtures {

// The public SRV/UAV/CBV table has three entries in another space.
// In the physical table t0,t1,t2,u6,b4 only u6 is used, at ordinal 3.
inline std::vector<uint8_t> SparseTableImage(uint8_t names=5, UINT space=0, UINT offset=96)
{
    const UINT words[]{
        0xbe850380,0xf40c0202,0xfa000000u|offset,0x7e040d00,0x7e060d01,
        0x7e080280,0x7e0a02f2,0xbf8cc07f,0xf0201f08,0x00020200,0xbf810000
    };
    constexpr UINT code=376;
    std::vector<UINT> raw((16+code+sizeof(words))/4);
    raw[0]=0x4d535346; raw[1]=0x101; raw[2]=code+sizeof(words);
    auto* p=raw.data()+4;
    p[0]=6;
    for (UINT i=2;i<24;++i) p[i]=0xdeadbeef;
    p[24]=112;
    auto* r=p+28;
    r[0]=code; r[2]=sizeof(words); r[10]=256; r[12]=356; r[14]=5; r[15]=1;
    r[20]=7; r[30]=0x80a; r[31]=r[32]=8; r[33]=1;
    const UINT table[]{
        3,0,1,0,4, 3,8,1,1,4, 3,16,1,2,4, 3,24,1,6,4, 3,32,1,4,4, 0x303,24,6,4,0x408
    };
    std::memcpy(p+64,table,sizeof(table));
    std::memcpy(p+code/4,words,sizeof(words));
    const UINT psv[]{0x30565350,88,52,0,0,0,0,0,UINT32_MAX,5,0,0,8,8,1,0,
                     1,24, 6,space,6,6,2,0};
    const uint8_t priv[]{
        0xdc,0xe2,1,0,0,1,0,0, 0x50,0,0x30,0,names,0,0x10,0,0xc0,0x10,0,0x80,0,0,0,0
    };
    return AttachComputePriv(AttachComputePsv(PackNativeShader(raw,5),psv),priv);
}

// The registered root has s3/space4 (clamp), then s3/space3 (border).
// PSV lists them in the opposite order. Neither the FSSM ordinals nor
// the address of the scalar tuple identify a host sampler register.
enum class SamplerLoop { None, Wave32, Wave64, Changed, Rejoin, RejoinChanged, Siblings, OuterChanged,
                         Aliased, Reordered, Gather, Dictionary, Rebased };
inline std::vector<uint8_t> MultiSamplerShader(uint32_t secondSpace=4, uint32_t lastAddress=0x92,
                                               uint32_t secondOrdinal=1, SamplerLoop loop=SamplerLoop::None)
{
    const bool aliases=loop==SamplerLoop::Aliased;
    const bool rejoin=loop==SamplerLoop::Rejoin || loop==SamplerLoop::RejoinChanged;
    const bool siblings=loop==SamplerLoop::Siblings || loop==SamplerLoop::OuterChanged;
    const bool gather=loop==SamplerLoop::Gather;
    const bool rebased=loop==SamplerLoop::Rebased;
    const bool dictionary=loop==SamplerLoop::Dictionary || rebased;
    const bool reordered=loop==SamplerLoop::Reordered || gather || dictionary;
    std::vector<uint32_t> words{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000020,
        0xb0000092,0xbe8103ff,0x100000,0xbe8203ff,0x04000000,0xbe830380,
        0x7e040d00,0x7e060d01,0x060404f0,0x060606f0,
        0x0e0404ff,0x3e800000,0x0e0606ff,0x3e800000,0xbf8cc07f,
    };
    if (dictionary) {
        // t7, t5, u6. The second texture supplies the green sample.
        words[4]=0xfa000040;
        words.insert(words.begin()+5,{0xf40c0602,0xfa000020});
    }
    if (gather) {
        // Keep the upper-left red tap. Switch to the linear sampler
        // at the same texel center for GBA before the lane exchange.
        words.insert(words.end(),{0xf11c0108,0x00020402,0xbf8c3f70,0x7e080307,
            0xbe8203ff,0x04500000,0xf09c0e08,0x00020502});
    } else {
        words.insert(words.end(),{0xf09c0108,0x00020402, // clamp R
            aliases ? 0xb0000092u : reordered ? 0xb0000000u : 0xb00001b6u,0xf09c0208,
            dictionary ? 0x00060502u : 0x00020502u,
            0xb0000000u|lastAddress});                    // restore clamp
    }
    if (aliases || reordered) {
        // Match SampleLaneShader's readback after three channel samples.
        // At lane 63 both WRAP and CLAMP select (3,3) for the G broadcast.
        if (!gather) words.insert(words.end(),{0xf09c0c08,0x00020602});
        words.insert(words.end(),{0xbf8c3f70,
            0xd8d4041f,0x04000004,0xd7600018,0x00017f05,0x7e0a0218,0xbf8cc07f});
    } else if (siblings) {
        // Each outer trip defines s0 inside the loop, before two
        // sibling sampling loops. Only s1..s3 come from the outer
        // header. Changing one of those at the outer latch is invalid.
        words.insert(words.end(),{0xbf8c3f70,0xb00001b6,0xbe9a0380,0x7e1a0280});
        const auto outer=words.size();
        words.push_back(0xb0000092);
        for (bool blue:{false,true}) {
            words.insert(words.end(),{0xbe990380,
                blue ? 0xf0900c0au : 0xf090010au,blue ? 0x00020602u : 0x00020402u,
                0x00000d03,0xbf8c3f70,0x81198119,0x7d840219,0xbf86fff9});
        }
        if (loop==SamplerLoop::OuterChanged) words.insert(words.end(),{0xbe8203ff,0x04500000});
        words.insert(words.end(),{0x811a811a,0x7d84021a});
        const auto back=uint16_t(outer-(words.size()+1));
        words.insert(words.end(),{0xbf860000u|back,0x7e0e0c1a});
    } else if (loop!=SamplerLoop::None) {
        // The low wave sees y=1 on the first visit. The high wave waits
        // for y=4. Store the iteration count in A and keep sampled B.
        words.push_back(0xbe990380);
        // Reload the address and a zero word on the first pass only.
        // A different address on just one predecessor invalidates the tuple.
        if (rejoin) words.insert(words.end(),{0xbf068019,0xbf840002,
            loop==SamplerLoop::RejoinChanged ? 0xb00001b6u : 0xb0000092u,0xbe830380});
        words.insert(words.end(),{0xf09c0c08,0x00020602,0xbf8c3f70,
            loop==SamplerLoop::Changed ? 0xb00001b6u : 0xbf800000u,
            0x81198119,0x7d840219,rejoin ? 0xbf86fff5u : 0xbf86fff9u,0x7e0e0c19});
    } else words.insert(words.end(),{0xf09c0c08,0x00020602,0xbf8c3f70});
    words.insert(words.end(),{0xf0201f08,0x00040400,0xbf810000});
    const auto length=UINT(words.size()*sizeof(uint32_t));
    constexpr uint32_t layout=256;
    const UINT used=layout+(rebased ? 9u : dictionary ? 7u : 4u)*20;
    const UINT code=used+(rebased ? 6u : dictionary ? 5u : 4u)*20;
    std::vector<uint32_t> raw((16+code+length)/4);
    raw[0]=0x4d535346;
    raw[1]=0x101;
    raw[2]=code+length;
    auto* p=raw.data()+4;
    p[0]=6;
    for (UINT i=2;i<24;++i) p[i]=0xdeadbeef;
    p[24]=112;
    auto* r=p+28;
    r[0]=code;
    r[2]=length;
    if (loop==SamplerLoop::Wave32 || loop==SamplerLoop::Changed || rejoin || siblings) r[5]=32;
    r[10]=layout;
    r[12]=used;
    r[14]=r[15]=4;
    r[20]=7;
    r[30]=0x80a;
    r[31]=r[32]=8;
    r[33]=1;
    if (dictionary) {
        r[14]=7;
        r[15]=5;
        const uint32_t tables[]{
            3,0,1,7,4, 3,8,1,5,4, 3,16,1,6,4,
            4,0,0,4,0, 4,0,0,3,256, 4,0,0,5,512, 4,0,0,6,768,
            0x300,0,7,4,0x408, 0x300,8,5,4,0x408, 0x303,16,6,4,0x408,
            0x401,0,3,0,0x10004, 0x401,0,4,0,4
        };
        std::memcpy(p+layout/4,tables,sizeof(tables));
        std::memcpy(p+code/4,words.data(),length);
        const uint32_t reflection[]{
            0x30565350,184,52,0,0,0,0,0,UINT32_MAX,5,0,0,8,8,1,0,
            5,24, 1,3,3,3,14,0, 1,3,4,4,14,0,
            3,3,7,7,2,0, 3,3,5,5,2,0, 6,3,6,6,2,0
        };
        if (!rebased) return AttachComputePsv(PackNativeShader(raw,5),reflection);
        // b10 and the heap occupy s5 and s6. The sampler dictionary
        // remains separate and has no corresponding public samplers.
        r[14]=9; r[15]=6; r[30]=0x80e;
        const UINT arguments[]{0,0,1,10,0x105, 5,0,1,0,6};
        const UINT constant[]{2,0,10,0,0x10504};
        std::memcpy(p+layout/4+35,arguments,sizeof(arguments));
        std::memcpy(p+used/4,tables+35,25*4);
        std::memcpy(p+used/4+25,constant,sizeof(constant));
        UINT extended[std::size(reflection)+6]{};
        std::memcpy(extended,reflection,sizeof(reflection));
        extended[1]+=24;
        ++extended[16];
        const UINT extra[]{2,0,10,10,13,0};
        std::memcpy(extended+std::size(reflection),extra,sizeof(extra));
        return AttachNativeFeatures(PackNativeShader(raw,5),extended,0x02000000u);
    }
    const UINT firstOrdinal=aliases || reordered ? 1u : 5u, secondReg=aliases || reordered ? 4u : 3u;
    const uint32_t tables[]{
        3,0,1,7,4, 3,8,1,6,4, 4,0,0,3,firstOrdinal<<8, 4,0,0,secondReg,secondOrdinal<<8,
        0x300,0,7,4,0x408, 0x303,8,6,4,0x408, 0x401,0,3,0,(firstOrdinal<<16)|4,
        0x401,0,secondReg,0,(secondOrdinal<<16)|4
    };
    static_assert(sizeof(tables)==8*20);
    std::memcpy(p+layout/4,tables,sizeof(tables));
    std::memcpy(p+code/4,words.data(),length);
    const uint32_t reflection[]{
        0x30565350,160,52,0,0,0,0,0,UINT32_MAX,5,0,0,8,8,1,0,
        4,24, 1,aliases ? 1u : 3u,3,3,14,0, 1,secondSpace,secondReg,secondReg,14,0,
        3,3,7,7,2,0, 6,3,6,6,2,0
    };
    return AttachComputePsv(PackNativeShader(raw,5),reflection);
}

inline std::vector<uint8_t> RebasedSamplerTable(UINT address=0x92)
{
    const uint8_t data[]{
        0xdc,0xe2,2,0,4,9,0,4, 0x3c,0,0x20,0,0xf4,0x10,0,0xc0,0,0,5,5,
        0,0,0x11,0x11,1,24,24,32,0xc4, 0,0,0x33,0x13,1,24,24,32,0xc3,
        0,0,0x22,0x12,1,24,24,32,0xc5, 0,0,0x44,0x14,1,24,24,32,0xc6
    };
    return AttachComputePriv(MultiSamplerShader(3,address,0,SamplerLoop::Rebased),data);
}

template<class Create, class Readback, class Pso, class Stage>
bool CheckNativeCompactSamplers(const Create& create, const Readback& readback, const Pso& pso,
                                const Stage& stage, const D3D12_STATIC_SAMPLER_DESC& clamp)
{
    // Two separate names (s4, s3 in space 1) in reverse reflection order
    // share a point-clamp state. The remapped creation root has neither.
    const auto base=MultiSamplerShader(1,0x92,0,SamplerLoop::Aliased);
    if (base.empty() || create(base)!=DXGI_ERROR_UNSUPPORTED || pso) return false;
    const auto shader=[&](UINT change=0, uint8_t delta=0) {
        uint8_t sampler[]{
            0xdc,0xe2,1,0,0,0,0,2,0,0,0,0,
            0,0,0x33,0x13,1,24,24,32,0x44,
            0,0,0x33,0x13,1,24,24,32,0x43,0,0
        };
        sampler[change]^=delta;
        return AttachComputePriv(base,sampler);
    };
    // Alter the ordinal's key, space, state, sampler count or padding.
    for (UINT byte:{20u,29u,14u,7u,31u})
        if (create(shader(byte,byte==29 ? 64 : 1))!=DXGI_ERROR_UNSUPPORTED || pso) return false;
    if (FAILED(create(shader())) || !pso || !readback()) return false;

    // FSSM and PRIV name s3,space3. The shifted root reuses s3 for WRAP
    // and moves the needed CLAMP state to s4. Demand independent evidence
    // of the table shift, matching space and the exact original state.
    const uint8_t one[]{
        0xdc,0xe2,1,0,0,0,0,1,0,0,0,0,
        0,0,0x33,0x13,1,24,24,32,0xc3,0,0,0
    };
    const auto moved=AttachComputePriv(SampleLaneShader(),one);
    const auto rejected=[&](const auto& code) {return create(code)==DXGI_ERROR_UNSUPPORTED && !pso;};
    D3D12_STATIC_SAMPLER_DESC states[]{clamp,clamp};
    // Both registered samplers have the same gather footprint. Only
    // s3 is POINT in PRIV. Require a unique, fully matching identity.
    states[0].Filter=D3D12_FILTER_ANISOTROPIC;
    states[0].MaxAnisotropy=4;
    states[1].ShaderRegister=4;
    states[1].Filter=D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    const auto gather=MultiSamplerShader(3,0x92,0,SamplerLoop::Gather);
    const auto keyed=[&](uint8_t filter, uint8_t key, uint8_t lod) {
        const uint8_t data[]{
            0xdc,0xe2,1,0,0,0,0,2,0,0,0,0,
            filter,0,0x33,0x13,1,24,24,32,0xc4,
            0,0,0x33,0x13,1,24,24,lod,key,0,0
        };
        return AttachComputePriv(gather,data);
    };
    if (!stage(1,states,false) || !rejected(gather) || !rejected(keyed(0,0xc3,32)) ||
        !rejected(keyed(0x14,0xc2,32)) || !rejected(keyed(0x14,0xc3,33)) ||
        FAILED(create(keyed(0x14,0xc3,32))) || !pso || !readback()) return false;
    states[0]=states[1]=clamp;
    states[0].AddressU=D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    states[1].ShaderRegister=4;
    if (!stage(1,states,false) || !rejected(moved)) return false;
    states[1].RegisterSpace=4;
    if (!stage(1,states) || !rejected(moved)) return false;
    states[1].RegisterSpace=3;
    states[1].MaxLOD=2;
    if (!stage(1,states) || !rejected(moved)) return false;
    states[1].MaxLOD=1;
    if (!stage(1,states) || !rejected(SampleLaneShader()) ||
        !rejected(AttachComputePriv(SampleLaneShader(0x91),one))) return false;
    if (FAILED(create(moved)) || !pso || !readback()) return false;

    // Full guest table t7,u6 and static s4 WRAP, s3 CLAMP. The creation
    // root has only WRAP. Both dictionaries must independently move.
    const uint8_t full[]{
        0xdc,0xe2,1,0,0,1,0,2, 0x2c,0, 0x10,0,0xe0, 0x10,0,0xc0, 0,0,
        0,0,0x11,0x11,1,24,24,32,0xc4,
        0,0,0x33,0x13,1,24,24,32,0xc3
    };
    const auto reordered=[&](UINT address=0x92) {
        return AttachComputePriv(MultiSamplerShader(3,address,0,SamplerLoop::Reordered),full);
    };
    for (auto& s:states) s.AddressU=s.AddressV=s.AddressW=D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    std::swap(states[0],states[1]);
    if (!stage(1,states) || !rejected(reordered())) return false;
    std::swap(states[0],states[1]);
    if (!stage(1,states,false) || !rejected(reordered())) return false;
    states[1].MaxLOD=2;
    if (!stage(1,states) || !rejected(reordered())) return false;
    states[1].MaxLOD=1;
    if (!stage(1,states) || !rejected(reordered(0x49)) ||
        FAILED(create(reordered())) || !pso || !readback()) return false;

    // s4 WRAP, s3 CLAMP are used. s5 MIRROR and s6 BORDER are present
    // only in the complete dictionary. PSV reverses the first two keys.
    const auto dictionary=[&](uint8_t last=4,UINT address=0x92) {
        const uint8_t data[]{
            0xdc,0xe2,1,0,0,1,0,4, 0x3c,0,0x20,0,0xf4,0x10,0,0xc0,0,0,
            0,0,0x11,0x11,1,24,24,32,0xc4, 0,0,0x33,0x13,1,24,24,32,0xc3,
            0,0,0x22,0x12,1,24,24,32,0xc5,
            0,0,uint8_t(last*17),uint8_t(16+last),1,24,24,32,0xc6,0,0
        };
        return AttachComputePriv(MultiSamplerShader(3,address,0,SamplerLoop::Dictionary),data);
    };
    D3D12_STATIC_SAMPLER_DESC mirror=clamp;
    mirror.AddressU=mirror.AddressV=mirror.AddressW=D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
    D3D12_STATIC_SAMPLER_DESC subset[]{states[1],mirror};
    // The public s3 names former s5. Duplicating its state destroys
    // uniqueness even though the first-use states still look valid.
    if (!stage(1,subset) || !rejected(dictionary(2)) || !rejected(dictionary(4,0x49)) ||
        FAILED(create(dictionary())) || !pso || !readback(2)) return false;
    D3D12_STATIC_SAMPLER_DESC expanded[]{mirror,states[1],mirror,clamp,mirror};
    expanded[2].ShaderRegister=5;
    expanded[3].ShaderRegister=6;
    expanded[3].AddressU=expanded[3].AddressV=expanded[3].AddressW=D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    expanded[4].ShaderRegister=7;
    // Each public resource class now has one name. The dropped sampler
    // must cross a retained key and all other states must still match.
    std::swap(expanded[0],expanded[1]);
    if (!stage(1,expanded,true,true) || !rejected(dictionary())) return false;
    std::swap(expanded[0],expanded[1]);
    return stage(1,expanded,true,true) && rejected(dictionary(2)) && rejected(dictionary(4,0x49)) &&
           SUCCEEDED(create(dictionary())) && pso && readback(2);
}

template<class Create, class Readback, class Pso>
bool CheckNativeMultiSampler(const Create& create, const Readback& sampleReadback, const Pso& pso,
                             ID3D12Resource* pixels, void*& mapped, const uint32_t* canaries)
{
    // Missing space, repeated PSV key, repeated FSSM ordinal and a final
    // inline MIRROR sampler absent from the root must all fail creation.
    if (create(MultiSamplerShader(5))!=DXGI_ERROR_UNSUPPORTED || pso ||
        create(MultiSamplerShader(3))!=DXGI_ERROR_UNSUPPORTED || pso ||
        create(MultiSamplerShader(4,0x92,5))!=DXGI_ERROR_UNSUPPORTED || pso ||
        create(MultiSamplerShader(4,0x49))!=DXGI_ERROR_UNSUPPORTED || pso ||
        create(MultiSamplerShader(4,0x92,1,SamplerLoop::OuterChanged))!=DXGI_ERROR_UNSUPPORTED || pso ||
        create(MultiSamplerShader(4,0x92,1,SamplerLoop::RejoinChanged))!=DXGI_ERROR_UNSUPPORTED || pso ||
        create(MultiSamplerShader(4,0x92,1,SamplerLoop::Changed))!=DXGI_ERROR_UNSUPPORTED || pso) return false;
    for (const auto loop:{SamplerLoop::None,SamplerLoop::Wave32,SamplerLoop::Wave64,SamplerLoop::Rejoin,
                          SamplerLoop::Siblings}) {
        if (FAILED(create(MultiSamplerShader(4,0x92,1,loop))) || !pso || !sampleReadback(1)) return false;
        bool exact=true;
        for (UINT y=0;y<8;++y) for (UINT x=0;x<8;++x) {
            const auto* clamped=canaries+64*(std::min)(y,3u)+4*(std::min)(x,3u);
            const float count=(loop==SamplerLoop::Wave32 || loop==SamplerLoop::Rejoin ||
                               loop==SamplerLoop::Siblings) && y>=4 ? 4.f : 1.f;
            const uint32_t expected[]{clamped[0],(x<4 && y<4) ? clamped[1] : 0u,clamped[2],
                loop==SamplerLoop::None ? clamped[3] : std::bit_cast<uint32_t>(count)};
            const auto* observed=static_cast<const uint8_t*>(mapped)+256*y+16*x;
            exact &= std::memcmp(observed,expected,sizeof(expected))==0;
        }
        pixels->Unmap(0,nullptr);
        if (!exact) return false;
    }
    return true;
}

} // namespace pc_compat::test_fixtures
