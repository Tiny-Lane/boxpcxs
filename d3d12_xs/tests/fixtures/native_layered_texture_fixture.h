#pragma once

#include "buffer_readback_fixture.h"
#include "native_compute_fixture.h"
#include "native_texture_fixture.h"
#include <array>
#include <bit>
#include <cstdio>
#include <utility>

namespace pc_compat::test_fixtures {

enum class SamplerJoin { CommonWait, PerEdgeWait, Missing, NoWait, Clobbered };

// The inline clamp sampler reads alpha at (3,2). That value selects
// between two SMEM loads into s24:s27. The common RGB sample must use
// whichever slot the executed edge chose, even after the heap is edited.
inline std::vector<uint8_t> JoinedSamplerShader(UINT reference, SamplerJoin mode)
{
    constexpr UINT wait=0xbf8cc07f, nop=0xbf800000;
    const bool common=mode==SamplerJoin::CommonWait;
    const bool missing=mode==SamplerJoin::Missing;
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000020,
        0xb0000092,0xbe8103ff,0x100000,0xbe8203ff,0x04000000,0xbe830380,
        0xbe870380,0x7e1002ff,0x3fb00000,0x7e1202ff,0x3f200000,0x7e140280,
        wait,0xf09c0808,0x00020708,0xbf8c3f70,0x7e3c0507,
        0xbf06ff1e,reference,0xbf850005,
        0xf4080603,0xfa000020,common || mode==SamplerJoin::NoWait ? nop : wait,
        mode==SamplerJoin::Clobbered ? 0xbe9b0380u : nop,0xbf820003,
        missing ? nop : 0xf4080603u,missing ? nop : 0xfa000030u,common ? nop : wait,
        common ? wait : nop,0xf0900708,0x00c20408,0xbf8c3f70,
        0xf0201f08,0x00040400,0xbf810000
    };
    return TwoViewShader(words,4,true,true,false,2,0,true,6,11);
}

template<class Create, class Readback, class Record, class Write>
bool CheckJoinedSamplers(const Create& create, const Readback& readback, const Record& record,
                         ID3D12Resource* pixels, void*& mapped, const uint32_t* canaries,
                         const Write& write, D3D12_SAMPLER_DESC sampler)
{
    const UINT alpha=canaries[143];
    for (auto mode:{SamplerJoin::Missing,SamplerJoin::NoWait,SamplerJoin::Clobbered})
        if (create(JoinedSamplerShader(alpha,mode))!=DXGI_ERROR_UNSUPPORTED) return false;
    // The first dispatch takes the wrap path. The alternative must still
    // be initialized and type-compatible before command recording succeeds.
    if (FAILED(create(JoinedSamplerShader(alpha^1u,SamplerJoin::CommonWait))) ||
        record()!=E_NOTIMPL) return false;
    sampler.AddressU=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.Filter=D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
    write(3,sampler);
    if (record()!=E_NOTIMPL) return false;
    sampler.Filter=D3D12_FILTER_MIN_MAG_MIP_POINT;
    write(3,sampler);
    const auto verify=[&](UINT x) {
        if (!readback(1)) return false;
        const auto* src=canaries+128+4*x;
        const UINT expected[]{src[0],src[1],src[2],alpha};
        bool exact=true;
        for (UINT y=0;y<8;++y) for (UINT col=0;col<8;++col)
            if (std::memcmp(static_cast<const UINT*>(mapped)+64*y+4*col,expected,sizeof(expected)))
                exact=false;
        pixels->Unmap(0,nullptr);
        return exact;
    };
    if (!verify(1) || FAILED(create(JoinedSamplerShader(alpha,SamplerJoin::PerEdgeWait))) ||
        !verify(3)) return false;
    sampler.AddressU=D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    write(3,sampler);
    if (!verify(1)) return false;
    // READFIRSTLANE provides a live byte offset. The implicit sample
    // needs all quad corners before validating that sampler. Reject both
    // a clobbered descriptor and an EXEC narrowed to the first column.
    if (create(HeapSamplerShader(32,0xbe9b0380,0xf0800708,true))!=DXGI_ERROR_UNSUPPORTED ||
        create(HeapSamplerShader(32,0x7da40080,0xf0800708,true))!=DXGI_ERROR_UNSUPPORTED ||
        FAILED(create(HeapSamplerShader(32,0xbf800000,0xf0800708,true))) || !verify(1)) return false;
    sampler.AddressU=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    write(2,sampler);
    const bool clamped=verify(3);
    sampler.AddressU=D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    write(2,sampler);
    return clamped;
}

// The descriptors occupy ordinals 0 and 2. The single group is 4x4x4,
// so the source and destination both need three address registers.
inline std::vector<uint8_t> VolumeLoadShader(UINT shape=4, UINT load=0xf0001f10,
                                              UINT tail=0x7e000000, UINT write=0xf0201f10)
{
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000040,0xbf8cc07f,
        load,0x00020400,tail,0xbf8c3f70,write,0x00040400,0xbf810000
    };
    return TwoViewShader(words,4,true,false,true,shape);
}

// The integer load aliases VDATA and VADDR. Put a nonzero high half
// above the slice, and exercise both v4:v5 and the NSA pair v4,v6.
inline std::vector<uint8_t> ArrayA16LoadShader(UINT load=0xf0001f2a, UINT tail=6)
{
    const bool nsa=(load&2)!=0;
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000040,
        0x34080290,0x38080900, // v4 = (y << 16) | x
        nsa ? 0x380c04ffu : 0x380a04ffu,0xabcd0000, // slice in low 16 bits
        0xbf8cc07f,load,0x40020404,nsa ? tail : 0xbf800000u,
        0xbf8c3f70,0xf0201f28,0x00040400,0xbf810000
    };
    return TwoViewShader(words,4,true,false,true,7);
}

// v4:v7 = ((x+.5)/4, (y+.5)/4, float(z), LOD or bias). Sample back into
// v4:v7. Untouched destination words must keep the original operands.
// NSA exchanges X and Y for LOD, or moves the bias before U,V,slice.
inline std::vector<uint8_t> ArraySampleShader(UINT op, UINT tail=0x7e000000,
                                              UINT store=0xf0201f28, UINT extra=0,
                                              UINT last=0x3f800000)
{
    const bool a16=(extra&0x40000000)!=0;
    const UINT opcode=(op>>18)&127;
    const bool bias=opcode==0x25 || opcode==0x26;
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000040,
        0xb0000092,0xbe8103ff,0x100000,0xbe8203ff,0x04000000,0xbe830380,
        0x7e080d00,0x7e0a0d01,0x060808f0,0x060a0af0,
        0x0e0808ff,0x3e800000,0x0e0a0aff,0x3e800000,0x7e0c0d02,0x7e0e02ff,last,
        // Only B_CL initializes v8. Other forms test reads of undefined v8.
        opcode==0x26 ? 0x7e1002f2u : 0xbf800000u,
        // A16 packs XY into v4 and the array slice into low v5.
        // Leave high v5 nonzero to detect a full-word slice read.
        a16 ? 0x7e081504u : 0xbf800000u,a16 ? 0xd58a4004u : 0xbf800000u,
        a16 ? 0x00000105u : 0xbf800000u,a16 ? 0x7e0a1506u : 0xbf800000u,
        0xbf8cc07f,op,extra|(bias ? 0x00020407u : (op&2) ? 0x00020405u : 0x00020404u),tail,
        0xbf8c3f70,store,0x00040400u|(extra&0x80000000u),0xbf810000
    };
    return TwoViewShader(words,4,true,true,true,7,0,false,5,9);
}

// Seven addresses span two NSA words. X and Y are transposed, slice
// remains independent, and a gradient of two texels selects mip one.
inline std::vector<uint8_t> ArrayGradientShader(bool coarse, UINT tail=0x00000604,
                                                UINT op=0xf0880f2c, bool a16=false)
{
    const bool cube=((op>>3)&7)==3;
    const bool lodClamp=((op>>18)&127)==0x23;
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000040,
        0xb0000092,0xbe8103ff,0x100000,0xbe8203ff,0x04000000,0xbe830380,
        0x7e080d00,0x7e0a0d01,0x060808f0,0x060a0af0,
        0x0e0808ff,0x3e800000,0x0e0a0aff,0x3e800000,0x7e0c0d02,
        0x7e0e02ff,coarse ? 0x3f000000u : 0x3e800000u,
        0x7e100280,0x7e1202ff,0x3e800000,
        // Fine gradients must honor a floor of one. Coarse gradients
        // must still choose mip one when the floor is zero.
        coarse ? 0x7e140280u : 0x7e1402f2u,
        // Cube coordinates start at one. The coarser read addresses
        // faces 2..5, exercising both signs of all three major axes.
        cube ? 0x060808f2u : 0xbf800000u,cube ? 0x060a0af2u : 0xbf800000u,
        cube && (coarse || lodClamp) ? 0x060c0cf4u : 0xbf800000u,
        // A16 pairs the slice with the minimum mip in v5, leaving
        // the four gradients at full precision.
        a16 ? 0x7e081504u : 0xbf800000u,a16 ? 0xd58a4004u : 0xbf800000u,
        a16 ? 0x00000105u : 0xbf800000u,a16 ? 0x7e0a1506u : 0xbf800000u,
        a16 && lodClamp ? 0xd58a4005u : 0xbf800000u,a16 && lodClamp ? 0x0000010au : 0xbf800000u,
        0xbf8cc07f,op,a16 ? 0x40020407u : 0x00020407u,
        a16 ? 0x04090808u : 0x05090808u,tail, // (v7,v8), (v8,v9), position
        0xbf8c3f70,0xf0201f28,0x00040400,0xbf810000
    };
    return TwoViewShader(words,4,true,true,true,7,cube ? 5 : 7,false,5,11);
}

// The 1D load and sample supply RG and BA respectively. A cube sample
// takes face-relative S,T and a face number rather than a direction.
inline std::vector<uint8_t> LayerSourceShader(bool line, bool lastFaces=false)
{
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000040,
        0xb0000092,0xbe8103ff,0x100000,0xbe8203ff,0x04000000,0xbe830380,
        0x7e080d00,0x7e0a0d01,0x060808f0,0x060a0af0,
        0x0e0808ff,0x3e800000,0x0e0a0aff,0x3e800000,0x7e0c0d02,0x7e0e02f2,
        line ? 0x7e000000u : 0x060808f2u,line ? 0x7e000000u : 0x060a0af2u,
        lastFaces ? 0x060c0cf4u : 0x7e000000u,0xbf8cc07f,
        line ? 0xf09c0c00u : lastFaces ? 0xf0900f18u : 0xf09c0f18u,
        line ? 0x00020604u : 0x00020404u,
        line ? 0xf0001300u : 0x7e000000u,line ? 0x00020400u : 0x7e000000u,
        0xbf8c3f70,0xf0201f28,0x00040400,0xbf810000
    };
    return TwoViewShader(words,4,true,true,true,7,line ? 1 : 5);
}

// RGB comes from the direct heap and alpha from the independently
// leased table. With D16 each supplies a pair, packed into v4 and v5.
// A different MIMG.DIM must not reinterpret a line as 2D.
inline std::vector<uint8_t> DirectLineShader(UINT slot, bool wrongShape=false, bool half=false)
{
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000040,
        0xb0000092,0xbe8103ff,0x100000,0xbe8203ff,0x04000000,0xbe830380,
        0xbe870380,0x7e1802ff,slot<<5,0x7e30050c,0xf40c0603,0x30000000,
        0x7e100d00,0x061010f0,0x0e1010ff,0x3e800000,0xbf8cc07f,
        wrongShape ? 0xf0001708u : half ? 0xf0001300u : 0xf0001700u,
        half ? 0x80060400u : 0x00060400u,
        half ? 0xf09c0c00u : 0xf09c0800u,half ? 0x80020508u : 0x00020708u,
        0xbf8c3f70,0xf0201f28,half ? 0x80040400u : 0x00040400u,0xbf810000
    };
    return TwoViewShader(words,4,true,true,true,7,1,true);
}

// Sample RGB from the direct slot and A from the leased SRV. Both see
// the same allocation, but only the array view skips the first slice.
// In the implicit case the four adjacent X lanes produce a two-texel
// gradient (mip 1); the array index is not part of that derivative.
inline std::vector<uint8_t> DirectLayerShader(UINT slot, UINT op, bool cube=false)
{
    const bool level=(op&0xfffc0000u)!=0xf09c0000u;
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000040,
        0xb0000092,0xbe8103ff,0x100000,0xbe8203ff,0x04000000,0xbe830380,
        0xbe870380,0x7e1802ff,slot<<5,0x7e30050c,0xf40c0603,0x30000000,
        0x7e080d00,0x7e0a0d01,0x060808f0,0x060a0af0,
        0x0e0808ff,0x3e800000,0x0e0a0aff,0x3e800000,0x7e0c0d02,0x7e0e02f2,
        cube ? 0x060808f2u : 0x7e000000u,cube ? 0x060a0af2u : 0x7e000000u,
        cube && level ? 0x060c0cf4u : 0x7e000000u,0xbf8cc07f,
        op,0x00060804,
        (level ? 0xf0900800u : 0xf09c0800u)|(cube ? 0x18u : 0x28u),0x00020b04,
        0xbf8c3f70,0xf0201f28,0x00040800,0xbf810000
    };
    return TwoViewShader(words,4,true,true,true,7,cube ? 5 : 7,true,5,13);
}

// A volume load and an array load both take three coordinates. Verify
// that the direct descriptor can still select the volume's Z plane.
inline std::vector<uint8_t> DirectVolumeShader(UINT slot)
{
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000040,
        0xbe870380,0x7e1802ff,slot<<5,0x7e30050c,0xf40c0603,0x30000000,
        0xbf8cc07f,0xf0001710,0x00060400,0xf0001810,0x00020700,
        0xbf8c3f70,0xf0201f10,0x00040400,0xbf810000
    };
    return TwoViewShader(words,4,true,false,true,4,0,true,5,13);
}

// Query both views. The backing resources have six and five slices,
// while each descriptor makes exactly four visible starting at slice 1.
inline std::vector<uint8_t> LayerExtentShader()
{
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000040,0xbf8cc07f,
        0x8700ff0c,0x0000ffff,0x8701ff14,0x0000ffff, // depth - 1
        0x9382ff0b,0x00040010,0x9383ff13,0x00040010, // last mip
        0x81008100,0x81018101,0x81028102,0x81038103,
        0x7e080c00,0x7e0a0c01,0x7e0c0c02,0x7e0e0c03,
        0xf0201f28,0x00040400,0xbf810000
    };
    return TwoViewShader(words,4,true,false,true,7);
}

// Read the existing DWORD from a UAV before the store establishes its
// integer type. Include both the SRV and a forced low bit in the result.
// Optionally add one to that texel using a separate NSA Y/Z pair after
// the full store retires. Every invocation owns a distinct texel.
inline std::vector<uint8_t> PackedLayerShader(UINT mask=1, UINT atomicTail=0)
{
    constexpr UINT nop=0xbf800000;
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000040,0xbf8cc07f,
        0xf0001028u|(mask<<8),0x00040400,0xf0001128,0x00020800,0xbf8c3f70,
        0x38080908,0x38080881,0x7e0a0304,0x7e0c0304,0x7e0e0304,
        0xf0201f28,0x00040400,atomicTail ? 0xbbfd0000u : nop,atomicTail ? 0x7e080281u : nop,
        atomicTail ? 0xf044112au : nop,atomicTail ? 0x00040400u : nop,atomicTail ? atomicTail : nop,0xbf810000
    };
    return TwoViewShader(words,4,true,false,true,7);
}

template<class Create, class Record, class Submit>
bool CheckNativeLayeredTexture(ID3D12Device* device, CommandQueueFixture& copy,
                               ID3D12Resource* volume, ID3D12Resource* pixels,
                               const Create& create, const Record& record, const Submit& submit, UINT slot)
{
    // Reject reflected dimensional mismatches, unused NSA bytes,
    // undefined LOD registers, multi-channel gathers and excess A16 addresses.
    if (create(VolumeLoadShader(7))!=DXGI_ERROR_UNSUPPORTED ||
        create(VolumeLoadShader(4,0xf0001f12,0x010201))!=DXGI_ERROR_UNSUPPORTED ||
        create(PackedLayerShader(1,0x00010201))!=DXGI_ERROR_UNSUPPORTED ||
        create(PackedLayerShader(3,0x00000201))!=DXGI_ERROR_UNSUPPORTED ||
        create(ArrayA16LoadShader(0xf0001f2a,0x106))!=DXGI_ERROR_UNSUPPORTED || // NSA padding
        create(ArrayA16LoadShader(0xf0001f2a,7))!=DXGI_ERROR_UNSUPPORTED || // missing slice
        create(ArrayA16LoadShader(0xf0041f2a))!=DXGI_ERROR_UNSUPPORTED || // packed mip
        create(ArrayA16LoadShader(0xf0001f12))!=DXGI_ERROR_UNSUPPORTED || // volume
        create(ArraySampleShader(0xf0900f10))!=DXGI_ERROR_UNSUPPORTED ||
        create(ArraySampleShader(0xf0900f28,0x7e000000,0xf0201f10))!=DXGI_ERROR_UNSUPPORTED ||
        create(ArraySampleShader(0xf0900f2a,0x01070604))!=DXGI_ERROR_UNSUPPORTED ||
        create(ArraySampleShader(0xf0900f2a,0x00080604))!=DXGI_ERROR_UNSUPPORTED ||
        create(ArraySampleShader(0xf0940f2a,0x00080504))!=DXGI_ERROR_UNSUPPORTED || // undefined slice
        create(ArrayGradientShader(true,0x00010604))!=DXGI_ERROR_UNSUPPORTED ||
        create(ArrayGradientShader(true,0x00000604,0xf0880f2a))!=DXGI_ERROR_UNSUPPORTED ||
        create(ArrayGradientShader(true,0x00001e04))!=DXGI_ERROR_UNSUPPORTED ||
        create(ArrayGradientShader(true,0x00010604,0xf0880f1c))!=DXGI_ERROR_UNSUPPORTED ||
        create(ArrayGradientShader(false,0x010a0604,0xf08c0f2c))!=DXGI_ERROR_UNSUPPORTED ||
        create(ArrayGradientShader(false,0x000b0604,0xf08c0f2c))!=DXGI_ERROR_UNSUPPORTED ||
        create(ArrayGradientShader(true,0x00000605,0xf0880f2c,true))!=DXGI_ERROR_UNSUPPORTED ||
        create(ArraySampleShader(0xf11c0328))!=DXGI_ERROR_UNSUPPORTED ||
        create(DirectLayerShader(slot,0xf0001718,true))!=DXGI_ERROR_UNSUPPORTED ||
        create(ArraySampleShader(0xf09c0f2a,0x00000604,0xf0201f28,0x40000000))!=DXGI_ERROR_UNSUPPORTED)
        return false;

    constexpr auto format=DXGI_FORMAT_R32G32B32A32_FLOAT;
    const auto heap=HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const auto texture=[&](D3D12_RESOURCE_DESC desc, D3D12_RESOURCE_STATES state,
                           Microsoft::WRL::ComPtr<ID3D12Resource>& out) {
        return SUCCEEDED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,
                          state,nullptr,IID_PPV_ARGS(out.GetAddressOf())));
    };
    Microsoft::WRL::ComPtr<ID3D12Resource> volumeOut, arrayIn, arrayOut, integerArray, line, upload;
    // Two mips per slice at offsets 0 and 1024 with 256-byte row pitch.
    // Both array views skip slice zero, leaving four visible slices.
    std::array<float,6*384> seed{};
    for (UINT i=0;i<seed.size();++i) seed[i]=float(i+100);
    auto lineDesc=Texture2DDesc(4,1,format);
    lineDesc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE1D;
    if (!texture(volume->GetDesc(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,volumeOut) ||
        !texture(lineDesc,D3D12_RESOURCE_STATE_COPY_DEST,line) ||
        !texture(Texture2DDesc(4,4,format,2,6),D3D12_RESOURCE_STATE_COPY_DEST,arrayIn) ||
        !texture(Texture2DDesc(4,4,format,1,5,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS,arrayOut) ||
        !texture(Texture2DDesc(4,4,DXGI_FORMAT_R32_UINT,2,5,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
                 D3D12_RESOURCE_STATE_COPY_DEST,integerArray) ||
        FAILED(CreateSeededUploadBuffer(device,seed.data(),sizeof(seed),upload)) ||
        FAILED(copy.BeginRecording())) return false;
    D3D12_TEXTURE_COPY_LOCATION lineDst{line.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION lineSrc{upload.Get(),D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    lineSrc.PlacedFootprint.Footprint={format,4,1,1,256};
    copy.List()->CopyTextureRegion(&lineDst,0,0,0,&lineSrc,nullptr);
    for (UINT z=0;z<6;++z) for (UINT mip=0;mip<2;++mip) {
        D3D12_TEXTURE_COPY_LOCATION dst{arrayIn.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION src{upload.Get(),D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.SubresourceIndex=z*2+mip;
        src.PlacedFootprint.Offset=1536*z+1024*mip;
        src.PlacedFootprint.Footprint={format,4u>>mip,4u>>mip,1,256};
        copy.List()->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        if (!mip && z<5) {
            dst.pResource=integerArray.Get();
            src.PlacedFootprint.Footprint.Format=DXGI_FORMAT_R32_UINT;
            copy.List()->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        }
    }
    // The earlier volume write test left its verified XYZ texture in COPY_SOURCE.
    const D3D12_RESOURCE_BARRIER ready[]{
        TransitionBarrier(line.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        TransitionBarrier(volume,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        TransitionBarrier(integerArray.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        TransitionBarrier(arrayIn.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
    };
    copy.List()->ResourceBarrier(static_cast<UINT>(std::size(ready)),ready);
    if (FAILED(copy.SubmitAndWait())) return false;

    D3D12_SHADER_RESOURCE_VIEW_DESC vs{},as{};
    vs.Format=as.Format=format;
    vs.Shader4ComponentMapping=as.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    vs.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE3D;
    vs.Texture3D.MipLevels=1;
    as.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    as.Texture2DArray={0,2,1,4,0,0.0f};
    D3D12_UNORDERED_ACCESS_VIEW_DESC vu{},au{};
    vu.Format=au.Format=format;
    vu.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE3D;
    vu.Texture3D.WSize=4;
    au.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    au.Texture2DArray={0,1,4,0};
    auto intSrv=as;
    auto intUav=au;
    intSrv.Format=intUav.Format=DXGI_FORMAT_R32_UINT;
    auto cubeSrv=vs,lineSrv=vs;
    cubeSrv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURECUBE;
    cubeSrv.TextureCube={0,2,0.f};
    lineSrv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE1D;
    lineSrv.Texture1D={0,1,0.f};
    enum class Source { Array, Line, Cube, Gather, Half, Dimensions, Packed, Atomic, WrongLine, WrongArray };
    const auto verify=[&](UINT mask, bool transpose=false, UINT mip=1, Source source=Source::Array) {
        const bool array=mask!=0;
        const bool packed=source==Source::Packed || source==Source::Atomic;
        const bool linear=source==Source::Line || source==Source::WrongLine;
        auto* output=packed ? integerArray.Get() : array ? arrayOut.Get() : volumeOut.Get();
        auto* input=linear ? line.Get() : array ? arrayIn.Get() : volume;
        const auto& srv=linear ? lineSrv : source==Source::Cube ? cubeSrv : array ? as : vs;
        if (FAILED(record(input,srv,output,packed ? intUav : array ? au : vu)) ||
            !submit() || FAILED(copy.BeginRecording())) return false;
        auto barrier=TransitionBarrier(output,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
        copy.List()->ResourceBarrier(1,&barrier);
        D3D12_TEXTURE_COPY_LOCATION src{output,D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION dst{pixels,D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.PlacedFootprint.Footprint={packed ? DXGI_FORMAT_R32_UINT : format,4,4,array ? 1u : 4u,256};
        for (UINT i=0;i<(array ? 4u : 1u);++i) {
            src.SubresourceIndex=packed ? 2*(i+1) : array ? i+1 : 0;
            dst.PlacedFootprint.Offset=i*1024;
            copy.List()->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        }
        std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
        copy.List()->ResourceBarrier(1,&barrier);
        void* mapped=nullptr;
        if (FAILED(copy.SubmitAndWait()) || FAILED(pixels->Map(0,nullptr,&mapped))) return false;
        bool exact=true;
        for (UINT z=0;z<4;++z) for (UINT y=0;y<4;++y) for (UINT x=0;x<4;++x) {
            if (packed) {
                const UINT row=384*(z+1)+64*y;
                const UINT bits=std::bit_cast<UINT>(seed[row+x])|std::bit_cast<UINT>(seed[row+4*x])|1u;
                const UINT actual=static_cast<const UINT*>(mapped)[256*z+64*y+x];
                const UINT expected=bits+UINT(source==Source::Atomic);
                if (exact && expected!=actual) {
                    std::printf("FAIL: packed layer (%u,%u,%u) expected %08x got %08x\n",x,y,z,expected,actual);
                    exact=false;
                }
                continue;
            }
            float expected[]{float(x),float(y),float(z),1.0f};
            if (source==Source::Dimensions) {
                expected[0]=expected[1]=4.f;
                expected[2]=2.f;
                expected[3]=1.f;
            } else if (source==Source::Gather) {
                const auto texel=[&](UINT u,UINT v) {
                    return seed[384*(z+1)+64*(std::min)(v,3u)+4*(std::min)(u,3u)];
                };
                expected[0]=texel(x,y+1);
                expected[1]=texel(x+1,y+1);
                expected[2]=texel(x+1,y);
                expected[3]=texel(x,y);
            } else if (array) {
                const UINT u=(transpose ? y : x)>>mip, v=(transpose ? x : y)>>mip;
                const UINT slice=source==Source::Cube ? z+2*mip : z+1;
                const auto* texel=seed.data()+4*u+(linear ? 0 : 384*slice+256*mip+64*v);
                if (source==Source::Half) expected[3]=0.f;
                UINT dstChannel=0;
                for (UINT i=0;i<4;++i)
                    if (mask&(1u<<i)) expected[dstChannel++]=texel[i];
                if (source==Source::WrongLine || source==Source::WrongArray)
                    expected[0]=expected[1]=expected[2]=0.f;
            }
            const auto* observed=static_cast<const uint8_t*>(mapped)+1024*z+256*y+16*x;
            if (exact && std::memcmp(observed,expected,sizeof(expected))!=0) {
                const auto* result=reinterpret_cast<const float*>(observed);
                std::printf("FAIL: layered texture source=%u mip=%u mask=%u (%u,%u,%u) "
                            "expected %g,%g,%g,%g got %g,%g,%g,%g\n",UINT(source),mip,mask,x,y,z,
                            expected[0],expected[1],expected[2],expected[3],
                            result[0],result[1],result[2],result[3]);
                exact=false;
            }
        }
        pixels->Unmap(0,nullptr);
        return exact;
    };
    // Each descriptor is valid for its own resource. Mixing shapes must
    // fail Close before the host shader can dereference either handle.
    if (FAILED(create(VolumeLoadShader())) ||
        record(arrayIn.Get(),as,volumeOut.Get(),vu)!=E_NOTIMPL ||
        record(volume,vs,arrayOut.Get(),au)!=E_NOTIMPL || !verify(0)) return false;
    if (FAILED(create(ArraySampleShader(0xf0900f28))) ||
        record(volume,vs,arrayOut.Get(),au)!=E_NOTIMPL ||
        record(integerArray.Get(),intSrv,arrayOut.Get(),au)!=E_NOTIMPL ||
        record(arrayIn.Get(),as,integerArray.Get(),intUav)!=E_NOTIMPL ||
        record(arrayIn.Get(),as,volumeOut.Get(),vu)!=E_NOTIMPL || !verify(15)) return false;
    return SUCCEEDED(create(ArrayA16LoadShader())) && verify(15,false,0) &&
           SUCCEEDED(create(ArrayA16LoadShader(0xf0001f28))) && verify(15,false,0) &&
           SUCCEEDED(create(DirectVolumeShader(slot))) && verify(0) &&
           SUCCEEDED(create(DirectLayerShader(slot,0xf09c0728))) && verify(15,false,0) &&
           SUCCEEDED(create(DirectLayerShader(slot,0xf0900728))) && verify(15) &&
           SUCCEEDED(create(DirectLayerShader(slot,0xf0800728))) && verify(15) &&
           SUCCEEDED(create(DirectLayerShader(slot,0xf09c0718))) && verify(15,false,0,Source::WrongArray) &&
           SUCCEEDED(create(DirectLayerShader(slot,0xf09c0718,true))) && verify(15,false,0,Source::Cube) &&
           SUCCEEDED(create(DirectLayerShader(slot,0xf0900718,true))) && verify(15,false,1,Source::Cube) &&
           SUCCEEDED(create(ArraySampleShader(0xf0900328))) && verify(3) &&
           SUCCEEDED(create(ArraySampleShader(0xf0900728))) && verify(7) &&
           SUCCEEDED(create(ArraySampleShader(0xf090052a,0x00070604))) && verify(5,true) &&
           SUCCEEDED(create(ArrayGradientShader(false))) && verify(15,true,0) &&
           SUCCEEDED(create(ArrayGradientShader(true))) && verify(15,true,1) &&
           SUCCEEDED(create(ArrayGradientShader(true,5,0xf0880f2c,true))) && verify(15,false,1) &&
           SUCCEEDED(create(ArrayGradientShader(false,0x604,0xf0880f1c))) && verify(15,true,0,Source::Cube) &&
           SUCCEEDED(create(ArrayGradientShader(true,0x604,0xf0880f1c))) && verify(15,true,1,Source::Cube) &&
           SUCCEEDED(create(ArrayGradientShader(true,5,0xf0880f1c,true))) && verify(15,false,1,Source::Cube) &&
           SUCCEEDED(create(ArrayGradientShader(false,0xa0604,0xf08c0f2c))) && verify(15,true,1) &&
           SUCCEEDED(create(ArrayGradientShader(true,0xa0604,0xf08c0f2c))) && verify(15,true,1) &&
           SUCCEEDED(create(ArrayGradientShader(false,5,0xf08c0f2c,true))) && verify(15,false,1) &&
           SUCCEEDED(create(ArrayGradientShader(false,0xa0604,0xf08c0f1c))) && verify(15,true,1,Source::Cube) &&
           // The 4 consecutive X lanes give mip 1 before bias. A16
           // takes -1 from the low half of v7, not its positive FP32
           // interpretation. The following NSA words still start at U.
           SUCCEEDED(create(ArraySampleShader(0xf0940f2a,0x00060504))) && verify(15,false,1) &&
           SUCCEEDED(create(ArraySampleShader(0xf0940f2a,0x00060504,0xf0201f28,0,0xbf800000))) &&
           verify(15,false,0) &&
           SUCCEEDED(create(ArraySampleShader(0xf0980f2a,0x08060504,0xf0201f28,0,0xbf800000))) &&
           verify(15,false,1) &&
           SUCCEEDED(create(ArraySampleShader(0xf0840f28,0x7e000000,0xf0201f28,0,0))) && verify(15,false,1) &&
           SUCCEEDED(create(ArraySampleShader(0xf0940f2a,0x00000504,0xf0201f28,0x40000000,0x3f80bc00))) &&
           verify(15,false,0) &&
           SUCCEEDED(create(ArraySampleShader(0xf09c0f28))) && verify(15,false,0) &&
           SUCCEEDED(create(ArraySampleShader(0xf09c0f28,0x7e000000,0xf0201f28,0x40000000))) &&
           verify(15,false,0) &&
           SUCCEEDED(create(ArraySampleShader(0xf11c0128,0x7e000000,0xf0201f28,0x40000000))) &&
           verify(15,false,0,Source::Gather) &&
           SUCCEEDED(create(ArraySampleShader(0xf11c0128))) && verify(15,false,0,Source::Gather) &&
           SUCCEEDED(create(ArraySampleShader(0xf0900728,0x7e000000,0xf0201f28,0x80000000))) &&
           verify(7,false,1,Source::Half) &&
           SUCCEEDED(create(LayerSourceShader(true))) && verify(15,false,0,Source::Line) &&
           SUCCEEDED(create(DirectLineShader(slot))) && verify(15,false,0,Source::Line) &&
           SUCCEEDED(create(DirectLineShader(slot,false,true))) && verify(15,false,0,Source::Line) &&
           SUCCEEDED(create(DirectLineShader(slot,true))) && verify(15,false,0,Source::WrongLine) &&
           SUCCEEDED(create(LayerSourceShader(false))) && verify(15,false,0,Source::Cube) &&
           SUCCEEDED(create(LayerSourceShader(false,true))) && verify(15,false,1,Source::Cube) &&
           SUCCEEDED(create(LayerExtentShader())) && verify(15,false,0,Source::Dimensions) &&
           SUCCEEDED(create(PackedLayerShader(3))) && record(arrayIn.Get(),as,integerArray.Get(),intUav)==E_NOTIMPL &&
           SUCCEEDED(create(PackedLayerShader())) && record(arrayIn.Get(),as,arrayOut.Get(),au)==E_NOTIMPL &&
           verify(15,false,0,Source::Packed) &&
           SUCCEEDED(create(VolumeLoadShader(4,0xf0001f10,0x7e000000,0xf0441110))) &&
           record(volume,vs,integerArray.Get(),intUav)==E_NOTIMPL &&
           SUCCEEDED(create(PackedLayerShader(1,0x00000201))) &&
           record(arrayIn.Get(),as,arrayOut.Get(),au)==E_NOTIMPL &&
           verify(15,false,0,Source::Atomic);
}

} // namespace pc_compat::test_fixtures
