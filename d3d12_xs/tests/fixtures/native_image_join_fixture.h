#pragma once

#include "buffer_readback_fixture.h"
#include "native_compute_fixture.h"
#include <array>
#include <cstdio>
#include <utility>

namespace pc_compat::test_fixtures {

enum class ImageJoinCase { Valid, MissingWait, WaitLeft, WaitRight, ClobberWord, MixedDimensions };

// Root b9 supplies s6. Both arms replace s0:s7, including the original
// table pointer and selector. Only the common epilogue consumes the UAV.
inline std::vector<uint8_t> NativeImageJoin(ImageJoinCase mode=ImageJoinCase::Valid)
{
    using Case=ImageJoinCase;
    constexpr UINT wait=0xbf8cc07f, nop=0xbf800000;
    const bool clobber=mode==Case::ClobberWord;
    const bool common=mode!=Case::MissingWait && mode!=Case::WaitLeft && mode!=Case::WaitRight;
    const UINT words[]{
        0xbe850380,0x7e040d00,0x7e060d01,0x7e080c06, // s5=0, v2:v4=float(x,y,selector)
        0xbf0a8206,0xbf840005,                       // s_cmp_lt_u32 s6,2; branch to u7 if false
        0xf40c0002,0xfa000000,0x7e0a02f2,            // u6, alpha=1
        mode==Case::WaitLeft ? wait : nop,0xbf820005,
        0xf40c0002,0xfa000020,0x7e0a02f4,            // u7, alpha=2
        mode==Case::WaitRight || clobber ? wait : nop,
        clobber ? 0xbe830380u : nop,                 // s3=0 after the load retires
        common ? wait : nop,0xf0201f08,0x00000200,0xbf810000
    };
    constexpr UINT layout=256, used=layout+60, code=used+60;
    std::vector<uint32_t> raw((16+code+sizeof(words))/4);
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
    r[5]=32; // One guest wave32.
    r[10]=layout;
    r[12]=used;
    r[14]=r[15]=3;
    r[20]=7;
    r[30]=0x80e; // seven user SGPRs, local XY in v0:v1
    r[31]=8;
    r[32]=4;
    r[33]=1;
    const UINT tables[]{
        3,0,1,6,4, 3,8,1,7,4, 0,0,1,9,0x106,
        0x303,0,6,4,0x408, 0x303,8,7,4,0x408, 2,0,9,0,0x10604
    };
    static_assert(sizeof(tables)==code-layout);
    std::memcpy(p+layout/4,tables,sizeof(tables));
    std::memcpy(p+code/4,words,sizeof(words));
    // 3D descriptors have the same eight-word width as 2D descriptors.
    const UINT psv[]{
        0x30565350,136,52,0,0,0,0,0,UINT32_MAX,5,0,0,8,4,1,0,
        3,24, 2,0,9,9,13,0, 6,3,6,6,2,0, 6,3,7,7,mode==Case::MixedDimensions ? 4u : 2u,0
    };
    return AttachComputePsv(PackNativeShader(raw,5),psv);
}

template<class Create, class Reject, class Bind, class Record, class Submit>
bool CheckNativeImageJoin(ID3D12Device* device, CommandQueueFixture& copy, ID3D12Resource* pixels,
                          const Create& create, const Reject& reject, const Bind& bind,
                          const Record& record, const Submit& submit)
{
    using Case=ImageJoinCase;
    for (const auto mode:{Case::MissingWait,Case::WaitLeft,Case::WaitRight,
                         Case::ClobberWord,Case::MixedDimensions}) {
        if (reject(NativeImageJoin(mode))) continue;
        std::fprintf(stderr,"image join accepted invalid case %u\n",UINT(mode));
        return false;
    }
    if (FAILED(create(NativeImageJoin()))) return false;

    constexpr auto format=DXGI_FORMAT_R32G32B32A32_FLOAT;
    const auto props=HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const auto desc=Texture2DDesc(8,4,format,1,1,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    Microsoft::WRL::ComPtr<ID3D12Resource> images[2], upload;
    // The same table and PSO survive all four dispatches. Check untouched
    // texels against explicit seeds first, then against the last writer.
    std::array<float,2*4*64> expected{};
    for (UINT i=0;i<expected.size();++i) expected[i]=-float(i+1);
    if (FAILED(CreateSeededUploadBuffer(device,expected.data(),sizeof(expected),upload)) ||
        FAILED(copy.BeginRecording())) return false;
    D3D12_TEXTURE_COPY_LOCATION texture[2]{}, buffer[2]{};
    for (UINT i=0;i<2;++i) {
        if (FAILED(device->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&desc,
                D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(images[i].GetAddressOf())))) return false;
        texture[i].pResource=images[i].Get();
        texture[i].Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        buffer[i].pResource=upload.Get();
        buffer[i].Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        buffer[i].PlacedFootprint.Offset=1024*i;
        buffer[i].PlacedFootprint.Footprint={format,8,4,1,256};
        copy.List()->CopyTextureRegion(&texture[i],0,0,0,&buffer[i],nullptr);
        const auto ready=TransitionBarrier(images[i].Get(),D3D12_RESOURCE_STATE_COPY_DEST,
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        copy.List()->ResourceBarrier(1,&ready);
        buffer[i].pResource=pixels;
        bind(i,images[i].Get());
    }
    if (FAILED(copy.SubmitAndWait())) return false;
    for (UINT selector:{0u,3u,1u,2u}) {
        if (FAILED(record(selector)) || !submit() || FAILED(copy.BeginRecording())) return false;
        for (UINT i=0;i<2;++i) {
            auto barrier=TransitionBarrier(images[i].Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_COPY_SOURCE);
            copy.List()->ResourceBarrier(1,&barrier);
            copy.List()->CopyTextureRegion(&buffer[i],0,0,0,&texture[i],nullptr);
            std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
            copy.List()->ResourceBarrier(1,&barrier);
        }
        void* mapped=nullptr;
        if (FAILED(copy.SubmitAndWait()) || FAILED(pixels->Map(0,nullptr,&mapped))) return false;
        const UINT selected=selector<2 ? 0u : 1u;
        bool exact=true;
        for (UINT i=0;i<2;++i) for (UINT y=0;y<4;++y) for (UINT x=0;x<8;++x) {
            const UINT offset=256*i+64*y+4*x;
            const float rgba[]{float(x),float(y),float(selector),float(i+1)};
            if (i==selected) std::memcpy(expected.data()+offset,rgba,sizeof(rgba));
            if (std::memcmp(static_cast<const uint8_t*>(mapped)+4*offset,
                            expected.data()+offset,sizeof(rgba))!=0 && exact) {
                std::fprintf(stderr,"image join selector=%u uav=%u x=%u y=%u mismatch\n",selector,i,x,y);
                exact=false;
            }
        }
        pixels->Unmap(0,nullptr);
        if (!exact) return false;
    }
    return true;
}

} // namespace pc_compat::test_fixtures
