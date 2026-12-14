#pragma once

#include "buffer_readback_fixture.h"
#include "native_compute_fixture.h"
#include <algorithm>
#include <array>
#include <cstdio>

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

// S0 is invariant across both loops. S1:S3 are materialized only at
// the outer header and S3 is free to change after the inner loop.
// Keep the sample count in alpha so the readback observes both latches.
inline std::vector<uint8_t> NestedSamplerShader(UINT inner=0xbf800000, UINT outer=0xbe830381)
{
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000020,
        0x7e040d00,0x7e060d01,0x060404f0,0x060606f0,
        0x0e0404ff,0x3e800000,0x0e0606ff,0x3e800000,0xbf8cc07f,
        0xb0000092,0xbe990382,0xbe9b0380,
        0xbe8103ff,0x100000,0xbe8203ff,0x04000000,0xbe830380,0xbe9a0382,
        0xf09c0708,0x00020402,0xbf8c3f70,inner,
        0x811b811b,0x811ac11a,0xbf06801a,0xbf84fff8,
        outer,0x8119c119,0xbf068019,0xbf84ffee,
        0x7e0e021b,0xf0201f08,0x00040400,0xbf810000
    };
    return TwoViewShader(words,4,true,true);
}

// The four consecutive guest lanes are four adjacent X coordinates.
// Their Y gradient (lane 2 minus lane 0) spans two texels, selecting
// mip 1. A desktop 2x2 quad or a forced zero LOD selects mip 0.
inline std::vector<uint8_t> QuadImageShader(bool explicitHalf, UINT destination=0x40040408)
{
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000020,
        0xb0000092,0xbe8103ff,0x100000,0xbe8203ff,0x04000000,0xbe830380,
        0x7e040d00,0x7e060d01,0x060404f0,0x060606f0,
        0x0e0404ff,0x3e800000,0x0e0606ff,0x3e800000,
        0xd76f0008,0x04012101, // v8 = (y << 16) | x
        0x7e1202ff,0x39003600,0x7e1402ff,0x3c00, // packed (.375,.625), LOD 1
        0xbf8cc07f,explicitHalf ? 0xf0900f08u : 0xf0800f08u,
        explicitHalf ? 0x40020409u : 0x00020402u,0xbf8c3f70,
        0xf0201f08,destination,0xbf810000
    };
    return TwoViewShader(words,4,true,true);
}

// The input view spans two mips of a 4x4 texture. The output is a
// single 8x8 UAV. Read the input descriptor as numbers only, reusing
// s9 before extracting height from s10, just as a register allocator can.
inline std::vector<uint8_t> ImageSizeShader(UINT first=0x90099e09, UINT wait=0xbf8cc07f,
                                           UINT mipField=0x0008000c)
{
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000020,wait,
        first,0x8f01820a,0x88010109,0x8701ff01,0x0000ffff, // (width - 1)
        0x9382ff0a,0x0010000e,0x9383ff0b,mipField,         // height - 1, last:base mip
        0x90009e11,0x8f188212,0x88001800,0x8700ff00,0x0000ffff,
        0x81018101,0x81028102,0x81008100,
        0x7e080c01,0x7e0a0c02,0x7e0c0c03,0x7e0e0c00,
        0xf0201f08,0x00040400,0xbf810000
    };
    return TwoViewShader(words,4,true);
}

// Sample outside U with a bound sampler, then sample alpha using the
// inline clamp sampler. The dynamic sampler lives at byte 32 (slot 2).
inline std::vector<uint8_t> HeapSamplerShader(UINT offset=32,UINT tail=0xbf800000,
                                             UINT sample=0xf09c0708,bool dynamic=false)
{
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000020,
        0xb0000092,0xbe8103ff,0x100000,0xbe8203ff,0x04000000,0xbe830380,
        // For a dynamic load, obtain the byte offset via READFIRSTLANE
        // and overwrite that SGPR with the sampled descriptor itself.
        0xbe870380,0x7e1002ff,offset,0x7e300508,
        0xf4080603,dynamic ? 0x30000000u : (0xfa000000u|offset),
        0x7e1002ff,0x3fb00000,0x7e1202ff,0x3f200000,
        0xbf8cc07f,tail,sample,0x00c20408,0xbf8c3f70,0xf09c0808,0x00020708,
        0xbf8c3f70,0xf0201f08,0x00040400,0xbf810000
    };
    return TwoViewShader(words,4,true,true,false,2,0,true,6,10);
}

// Sample RGB through an independently indexed heap and alpha through
// the table. The SMEM destination aliases its byte-offset register.
inline std::vector<uint8_t> DirectSampleShader(UINT slot, bool level=false,
                                              UINT wait=0xbf8cc07f, UINT tail=0xbf800000)
{
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000020,
        0xb0000092,0xbe8103ff,0x100000,0xbe8203ff,0x04000000,0xbe830380,
        0xbe870380,0x7e1802ff,slot<<5,0x7e30050c,0xf40c0603,0x30000000,
        0x7e1002ff,0x3ec00000,0x7e1202ff,0x3f200000,0x7e1402f2,
        wait,tail,level ? 0xf0900708u : 0xf09c0708u,0x00060408,
        0xf09c0808,0x00020708,0xbf8c3f70,0xf0201f08,0x00040400,0xbf810000
    };
    return TwoViewShader(words,4,true,true,false,2,0,true);
}

template<class Create, class Readback>
bool CheckNativeTexture(const Create& create, const Readback& sampleReadback,
                        ID3D12Resource* pixels, void*& mapped, const uint32_t* canaries, UINT slot)
{
    // An explicit LOD consumes the second NSA byte. LZ cannot use it,
    // and A16 LZ fits in a single word and cannot use NSA at all.
    // Also reject empty masks, undefined Y, VGPR overflow and use of
    // a still-pending result even if the final store waits.
    const auto pipeline=[&](const char* name, const auto& shader, bool accept=false) {
        const HRESULT result=create(shader);
        if (accept ? SUCCEEDED(result) : result==DXGI_ERROR_UNSUPPORTED) return true;
        std::printf("FAIL: native texture %s expected %s, got 0x%08x\n",
                    name,accept ? "PSO" : "rejection",UINT(result));
        return false;
    };
    const auto verify=[&](const char* name, const auto& shader, const auto& expected, UINT extent=8) {
        if (!pipeline(name,shader,true)) return false;
        if (!sampleReadback(1)) {
            std::printf("FAIL: native texture %s submit or map\n",name);
            return false;
        }
        bool exact=true;
        for (UINT y=0;y<extent;++y) for (UINT x=0;x<extent;++x) {
            const auto* observed=static_cast<const uint32_t*>(mapped)+64*y+4*x;
            const auto reference=expected(x,y);
            for (UINT i=0;i<4;++i) {
                if (exact && reference[i]!=observed[i]) {
                    std::printf("FAIL: native texture %s (%u,%u) channel %u expected %08x, got %08x\n",
                                name,x,y,i,reference[i],observed[i]);
                    exact=false;
                }
            }
        }
        pixels->Unmap(0,nullptr);
        return exact;
    };
    if (!pipeline("empty mask",ZeroLodShader(0xf09c000a)) ||
        !pipeline("explicit NSA",ZeroLodShader(0xf090050a,0x308),true) ||
        !pipeline("extra NSA byte",ZeroLodShader(0xf09c050a,0x308)) ||
        !pipeline("packed NSA",ZeroLodShader(0xf09c050a,8,0x40020402)) ||
        !pipeline("undefined Y",ZeroLodShader(0xf09c050a,10)) ||
        !pipeline("VGPR overflow",ZeroLodShader(0xf09c050a,8,0x0002ff02)) ||
        !pipeline("missing wait",ZeroLodShader(0xf09c050a,8,0x00020402,0xbf8c3f73)) ||
        !pipeline("undefined packed XY",QuadImageShader(false,0x4004040b))) return false;
    if (!verify("zero LOD",ZeroLodShader(),[&](UINT x, UINT y) {
        const UINT row=64*(std::min)(y,3u), col=4*(std::min)(x,3u);
        return std::array{canaries[64+col],canaries[64+col+2],
                          canaries[row+col+1],canaries[2*64+4+3]};
    })) return false;
    if (!pipeline("changed inner sampler",NestedSamplerShader(0xbe830381)) ||
        !pipeline("changed inherited sampler",NestedSamplerShader(0xbf800000,0xb00001b6)) ||
        !verify("nested sampler",NestedSamplerShader(),[&](UINT x,UINT y) {
            const UINT texel=64*(std::min)(y,3u)+4*(std::min)(x,3u);
            return std::array{canaries[texel],canaries[texel+1],canaries[texel+2],4u};
        })) return false;
    for (bool half:{false,true}) {
        if (!verify(half ? "A16 explicit LOD" : "implicit LOD",QuadImageShader(half),[&](UINT x, UINT y) {
            const UINT u=half ? 0 : (std::min)(x/2,1u);
            const UINT v=half ? 1 : (std::min)(y/2,1u);
            return canaries+256+64*v+4*u;
        })) return false;
    }
    if (!pipeline("direct descriptor wait",DirectSampleShader(slot,false,0xbf800000)) ||
        !pipeline("direct descriptor tail",DirectSampleShader(slot,false,0xbf8cc07f,0xbe9f0380)))
        return false;
    for (UINT mode=0;mode<3;++mode) {
        const bool mip=mode==1, invalid=mode==2;
        const UINT base=mip ? 256+64 : 128+4;
        if (!verify(invalid ? "direct OOB" : mip ? "direct level" : "direct zero LOD",
                    DirectSampleShader(invalid ? UINT_MAX : slot,mip),[&](UINT,UINT) {
            return std::array{invalid ? 0u : canaries[base],invalid ? 0u : canaries[base+1],
                              invalid ? 0u : canaries[base+2],canaries[128+4+3]};
        })) return false;
    }
    return pipeline("address word",ImageSizeShader(0x90099e08)) &&
           pipeline("format bit",ImageSizeShader(0x90099d09)) &&
           pipeline("swizzle bit",ImageSizeShader(0x90099e09,0xbf8cc07f,0x0008000b)) &&
           pipeline("descriptor wait",ImageSizeShader(0x90099e09,0xbf800000)) &&
           verify("view dimensions",ImageSizeShader(),[](UINT,UINT) {
               return std::array{0x40800000u,0x40800000u,0x41800000u,0x41000000u};
           },4);
}

// The root DWORD indexes the live heap. Preserve t7's canary in s28,
// just beyond the eight descriptor words that overwrite the byte offset.
inline std::vector<uint8_t> DirectTextureStore(UINT load=0xf40c0504, UINT wait=0xbf8cc07f,
                                              UINT tail=0xbf800000, UINT store=0xf0201f08,
                                              bool packed=false)
{
    if (packed) {
        // A16 packs X/Y and D16 independently packs two pairs of values.
        // The last store has Y=1, outside the only visible row.
        return TwoTableProgram({
            0xf4200706,0xfa000000,0xbf8cc07f,0xbe880307,0x8f148506,load,0x28000000,wait,tail,
            0x7e0002ff,0x3c00bc00,0x7e0202ff,0x40003800,
            0x7e080280,store,0xc0050004,
            0x7e0002ff,0x3c003c00,0x7e080281,store,0xc0050004,
            0x7e0802ff,0x00010001,0x7e000280,store,0xc0050004,
            0x7e00021c,0x7e020206,0xe0740000,0x80040000
        },9,1,0,0,5);
    }
    return TwoTableProgram({
        0xf4200706,0xfa000000,0xbf8cc07f,0xbe880307,0x8f148506,load,0x28000000,wait,tail,
        0x7e00021c,0x7e0202f2,0x7e0402f0,0x7e0602f4,
        0x7e0c0280, // Define Z so the 3D rejection tests DIM alone.
        0x7e080281,0x7e0a0280,store,0x00050004,                            // (1,0)
        0x7e080280,0x7e0002f3,store,0x00050004,                            // (0,0)
        // Adjacent X and Y must be discarded. Clamping or wrapping
        // either write would corrupt a previously observed red channel.
        0x7e080282,0x7e0002f4,store,0x00050004,                            // (2,0)
        0x7e080281,0x7e0a0281,store,0x00050004,                            // (1,1)
        0x7e00021c,0x7e020206,0xe0740000,0x80040000                       // u6 control after stores
    },9,1,0,0,5);
}

template<class Reject,class Bind,class CheckPair>
bool CheckDirectTextureStore(ID3D12Device* device, CommandQueueFixture& copy,
                             ID3D12Resource* pixels, UINT canary, const Reject& reject,
                             const Bind& bind, const CheckPair& checkPair)
{
    if (!reject(DirectTextureStore(0xf4080504)) ||                       // four DWORD buffer
        !reject(DirectTextureStore(0xf40c0504,0xbf800000)) ||            // still pending
        !reject(DirectTextureStore(0xf40c0504,0xbf8cc07f,0xbe9b0380)) || // overwrite s27
        !reject(DirectTextureStore(0xf40c0504,0xbf8cc07f,0xbf800000,0xf0201708)) ||
        !reject(DirectTextureStore(0xf40c0504,0xbf8cc07f,0xbf800000,0xf0201f10))) return false;
    const auto props=HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const UINT expected[]{0xbf800000,0x3f800000,0x3f000000,0x40000000,
                          canary,0x3f800000,0x3f000000,0x40000000};
    for (auto format:{DXGI_FORMAT_R32G32B32A32_FLOAT,DXGI_FORMAT_R32G32B32A32_UINT,
                      DXGI_FORMAT_R32G32B32A32_SINT,DXGI_FORMAT_R32_FLOAT,DXGI_FORMAT_R32_UINT}) {
        const auto desc=Texture2DDesc(2,1,format,1,1,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        Microsoft::WRL::ComPtr<ID3D12Resource> texture;
        if (FAILED(device->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&desc,
                D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&texture)))) return false;
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        view.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
        view.Format=format;
        bind(texture.Get(),view);
        const bool packed=format==DXGI_FORMAT_R32_FLOAT;
        if (!checkPair(packed ? DirectTextureStore(0xf40c0504,0xbf8cc07f,0xbf800000,0xf0201f08,true) :
                               DirectTextureStore(),canary,20u) || FAILED(copy.BeginRecording())) return false;
        const auto barrier=TransitionBarrier(texture.Get(),D3D12_RESOURCE_STATE_COMMON,
                                              D3D12_RESOURCE_STATE_COPY_SOURCE);
        copy.List()->ResourceBarrier(1,&barrier);
        D3D12_TEXTURE_COPY_LOCATION src{texture.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION dst{pixels,D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.PlacedFootprint.Footprint={format,2,1,1,256};
        copy.List()->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        void* mapped=nullptr;
        if (FAILED(copy.SubmitAndWait()) || FAILED(pixels->Map(0,nullptr,&mapped))) return false;
        const auto* actual=static_cast<const UINT*>(mapped);
        const bool scalar=packed || format==DXGI_FORMAT_R32_UINT;
        const bool exact=scalar ? actual[0]==expected[0] && actual[1]==(packed ? 0x3f800000u : canary) :
                                  !std::memcmp(actual,expected,sizeof(expected));
        if (!exact) std::fprintf(stderr,"FAIL: direct texture store format=%u red=%08x,%08x\n",
                                 UINT(format),actual[0],actual[scalar ? 1 : 4]);
        pixels->Unmap(0,nullptr);
        if (!exact) return false;
    }
    return true;
}

// Read the same allocation through both integer classes. At (1,2)
// the seeded red byte has its sign bit set. Swapping in alpha also
// verifies that the live SRV mapping survives the direct-heap lookup.
template<class BindAndRead>
bool CheckNativeIntegerTexture(ID3D12Device* device, CommandQueueFixture& copy,
                               ID3D12Resource* upload, const UINT* seed, const BindAndRead& read)
{
    const auto props=HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const auto desc=Texture2DDesc(4,4,DXGI_FORMAT_R8G8B8A8_TYPELESS);
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    if (FAILED(device->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&desc,
               D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&resource))) ||
        FAILED(copy.BeginRecording())) return false;
    D3D12_TEXTURE_COPY_LOCATION dst{resource.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION src{upload,D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint.Footprint={DXGI_FORMAT_R8G8B8A8_UINT,4,4,1,256};
    copy.List()->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    const auto barrier=TransitionBarrier(resource.Get(),D3D12_RESOURCE_STATE_COPY_DEST,
                                         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    copy.List()->ResourceBarrier(1,&barrier);
    if (FAILED(copy.SubmitAndWait())) return false;
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    view.Texture2D.MipLevels=1;
    view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    const UINT word=seed[64*2+1], red=word&255u, alpha=word>>24;
    const auto extend=[](UINT byte){return byte>=128 ? byte|0xffffff00u : byte;};
    if (red<128 || red==alpha) return false;
    view.Format=DXGI_FORMAT_R8G8B8A8_UINT;
    if (!read(resource.Get(),view,red)) return false;
    view.Format=DXGI_FORMAT_R8G8B8A8_SINT;
    if (!read(resource.Get(),view,extend(red))) return false;
    view.Shader4ComponentMapping=D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(3,1,2,0);
    return read(resource.Get(),view,extend(alpha));
}

} // namespace pc_compat::test_fixtures
