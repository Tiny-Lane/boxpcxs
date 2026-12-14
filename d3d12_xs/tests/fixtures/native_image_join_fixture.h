#pragma once

#include "buffer_readback_fixture.h"
#include "native_compute_fixture.h"
#include <array>
#include <cstdio>
#include <utility>

namespace pc_compat::test_fixtures {

enum class ImageJoinCase { Valid, MissingWait, WaitLeft, WaitRight, ClobberWord, MixedDimensions, MissingReadWait,
                           Atomic64, MissingFlag, MissingSfi, MissingVmcnt };
enum class JoinView { Texture, Raw, Typed };

// Root b9 supplies s6. Both arms replace s0:s7, including the original
// table pointer and selector. Only the common epilogue consumes the UAV.
inline std::vector<uint8_t> NativeImageJoin(ImageJoinCase mode, JoinView view=JoinView::Texture)
{
    using Case=ImageJoinCase;
    const bool buffer=view!=JoinView::Texture, typed=view==JoinView::Typed;
    const bool typedRight=typed && mode!=Case::MixedDimensions;
    constexpr UINT wait=0xbf8cc07f, nop=0xbf800000;
    const bool clobber=mode==Case::ClobberWord;
    const bool common=mode!=Case::MissingWait && mode!=Case::WaitLeft && mode!=Case::WaitRight;
    const bool restore=mode==Case::Valid || mode==Case::MissingReadWait;
    std::vector<UINT> joined{
        0xbe850380,0x7e040d00,0x7e060d01,0x7e080c06, // s5=0, v2:v4=float(x,y,selector)
        0xbf0a8206,0xbf840005,                       // s_cmp_lt_u32 s6,2; branch to u7 if false
        0xf40c0002,0xfa000000,0x7e0a02f2,            // u6, alpha=1
        mode==Case::WaitLeft ? wait : nop,restore ? 0xbf82000au : 0xbf820005u,
        0xf40c0002,0xfa000020,0x7e0a02f4,            // u7, alpha=2
        mode==Case::WaitRight || clobber || restore ? wait : nop,
        clobber ? 0xbe830380u : nop,                 // s3=0 after the load retires
    };
    if (buffer) {
        // S_LOAD_DWORDX4 retains s4:s7. Both arms still replace s0:s3.
        joined[6]=joined[11]=0xf4080002;
    }
    // The right arm spills and restores u7's first word through v7[0].
    // Overwriting s0 with zero would select u6 if only its tag survived.
    if (restore) joined.insert(joined.end(),{0xd7610007,0x00010000,0xbe800380,0xd7600000,0x00010107});
    // Read the selected red channel, add it to x, and write the joined
    // UAV. Different seeds detect a wrong read even with a correct store.
    if (typed) {
        // FORMAT_XYZW IDXEN on R32_UINT writes just X (selector+x).
        // All four source words are present, with distinct unused values.
        joined.insert(joined.end(),{common ? wait : nop,0x4a060006,0x7e08028b,
            0x7e0a028c,0x7e0c028d,0xe01c2000,0x80000300,0xbf810000});
    } else if (buffer) {
        // BUFFER_STORE_DWORDX4 OFFEN at 16*x. Only lanes 0 and 1 fit
        // the selected 32-byte view. Every other store must be suppressed.
        joined.insert(joined.end(),{common ? wait : nop,0x34040084,0x7e060206,0x7e080300,
            0x7e0a0282,0x7e0c0283,0xe0781000,0x80000302,0xbf810000});
    } else joined.insert(joined.end(),{common ? wait : nop,0xf0001108,0x00000600,
        mode==Case::MissingReadWait ? nop : 0xbf8c3f70u,0x06040506,0xf0201f08,0x00000200,0xbf810000});
    // Load u6 into v4:v5 and read its pre-UMAX value through GLC into
    // v2:v3. Add corresponding DWORDs and issue a second maximum on u7.
    const UINT atomic[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000020,
        0x7e040206,0x7e060282,wait,0xf0001308,0x00020400,0xbf8c3f70,
        0xf05c3308,0x00020200,mode==Case::MissingVmcnt ? nop : 0xbf8c3f70u,
        0x4a040504,0x4a060705,0xf05c1308,0x00040200,0xbf810000
    };
    const bool wide=mode>=Case::Atomic64;
    const UINT bytes=wide ? sizeof(atomic) : UINT(joined.size()*sizeof(UINT));
    constexpr UINT layout=256, used=layout+60, code=used+60;
    std::vector<uint32_t> raw((16+code+bytes)/4);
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
    r[5]=32; // One guest wave32.
    r[10]=layout;
    r[12]=used;
    r[14]=r[15]=3;
    r[20]=7;
    r[30]=0x80e; // seven user SGPRs, local XY in v0:v1
    r[31]=buffer ? 32 : 8;
    r[32]=buffer ? 1 : 4;
    r[33]=1;
    const UINT tables[]{
        3,0,1,6,4, 3,8,1,7,4, 0,0,1,9,0x106,
        0x303,0,6,buffer && !typed ? 1u : 4u,buffer ? 0x404u : 0x408u,
        0x303,8,7,buffer && !typedRight ? 1u : 4u,buffer ? 0x404u : 0x408u, 2,0,9,0,0x10604
    };
    static_assert(sizeof(tables)==code-layout);
    std::memcpy(p+layout/4,tables,sizeof(tables));
    std::memcpy(p+code/4,wide ? atomic : joined.data(),bytes);
    if (buffer) {
        const UINT psv[]{0x30565350,136,52,0,0,0,0,0,UINT32_MAX,5,0,0,32,1,1,0,
            3,24, 2,0,9,9,13,0, typed ? 6u : 7u,3,6,6,typed ? 10u : 11u,0,
            typedRight ? 6u : 7u,3,7,7,typedRight ? 10u : 11u,0};
        return AttachComputePsv(PackNativeShader(raw,5),psv);
    }
    // 3D descriptors have the same eight-word width as 2D descriptors.
    const UINT psv[]{
        0x30565350,136,52,0,0,0,0,0,UINT32_MAX,5,0,0,8,4,1,0,
        3,24, 2,0,9,9,13,0, 6,3,6,6,2,UINT(wide && mode!=Case::MissingFlag),
        6,3,7,7,mode==Case::MixedDimensions ? 4u : 2u,UINT(wide)
    };
    return AttachNativeFeatures(PackNativeShader(raw,5),psv,wide && mode!=Case::MissingSfi ? 0x00408000u : 0u);
}

template<class Create, class Reject, class Record, class Submit>
bool CheckNativeBufferJoin(ID3D12Resource* readback, const Create& create, const Reject& reject,
                           const Record& record, const Submit& submit, JoinView view)
{
    using Case=ImageJoinCase;
    // Both descriptors are individually well-formed, but the right RAW
    // candidate cannot satisfy the FORMAT store at the common epilogue.
    if (view==JoinView::Typed && !reject(NativeImageJoin(Case::MixedDimensions,view))) return false;
    for (const auto mode:{Case::MissingWait,Case::WaitLeft,Case::WaitRight,Case::ClobberWord})
        if (!reject(NativeImageJoin(mode,view))) {
            std::fprintf(stderr,"buffer join invalid=%u accepted\n",UINT(mode));
            return false;
        }
    const auto hr=create(NativeImageJoin(Case::Valid,view));
    if (FAILED(hr)) {
        std::fprintf(stderr,"buffer join create=0x%08lx\n",hr);
        return false;
    }
    // Each view occupies half the buffer. Once both halves are written,
    // check the untouched half against its last dispatch as well.
    UINT last[2]{UINT_MAX,UINT_MAX};
    for (UINT value:{1u,3u,0u,2u}) {
        void* bytes=nullptr;
        const auto close=record(value,true);
        if (FAILED(close) || !submit() || FAILED(readback->Map(0,nullptr,&bytes))) {
            std::fprintf(stderr,"buffer join selector=%u close=0x%08lx\n",value,close);
            return false;
        }
        last[value/2]=value;
        bool exact=true;
        for (UINT i=0;i<2;++i) if (last[i]!=UINT_MAX) {
            UINT expected[]{last[i],0,2,3,last[i],1,2,3};
            if (view==JoinView::Typed)
                for (UINT x=0;x<8;++x) expected[x]=last[i]+x;
            const auto* got=static_cast<const UINT*>(bytes)+8*i;
            if (std::memcmp(got,expected,sizeof(expected))) {
                std::fprintf(stderr,"buffer join selector=%u uav=%u got=%u,%u,%u,%u,%u,%u,%u,%u\n",
                    value,i,got[0],got[1],got[2],got[3],got[4],got[5],got[6],got[7]);
                exact=false;
            }
        }
        readback->Unmap(0,nullptr);
        if (!exact) return false;
    }
    return true;
}

template<class Create, class Reject, class Bind, class Record, class Submit>
bool CheckNativeImageJoin(ID3D12Device* device, CommandQueueFixture& copy, ID3D12Resource* pixels,
                          const Create& create, const Reject& reject, const Bind& bind,
                          const Record& record, const Submit& submit, bool wide=false)
{
    using Case=ImageJoinCase;
    for (const auto mode:{Case::MissingWait,Case::WaitLeft,Case::WaitRight,
                         Case::ClobberWord,Case::MixedDimensions,Case::MissingReadWait,Case::MissingFlag,
                         Case::MissingSfi,Case::MissingVmcnt}) {
        if ((mode>=Case::Atomic64)!=wide) continue;
        if (reject(NativeImageJoin(mode))) continue;
        std::fprintf(stderr,"image join accepted invalid case %u\n",UINT(mode));
        return false;
    }
    if (wide) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS9 typed{};
        D3D12_FEATURE_DATA_D3D12_OPTIONS11 heap{};
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 integer{};
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1,&integer,sizeof(integer))) ||
            !integer.Int64ShaderOps ||
            FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9,&typed,sizeof(typed))) ||
            !typed.AtomicInt64OnTypedResourceSupported ||
            FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS11,&heap,sizeof(heap))) ||
            !heap.AtomicInt64OnDescriptorHeapResourceSupported)
            return reject(NativeImageJoin(Case::Atomic64));
    }
    if (FAILED(create(NativeImageJoin(wide ? Case::Atomic64 : Case::Valid)))) return false;

    const auto format=wide ? DXGI_FORMAT_R32G32_UINT : DXGI_FORMAT_R32G32B32A32_FLOAT;
    const auto props=HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const auto desc=Texture2DDesc(8,4,format,1,1,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    Microsoft::WRL::ComPtr<ID3D12Resource> images[2], upload;
    // The same table and PSO survive all four dispatches. Check untouched
    // texels against explicit seeds first, then against the last writer.
    std::array<UINT,2*4*64> expected{};
    for (UINT i=0;i<expected.size();++i) {
        const float seed=-float(i+1);
        if (!wide) std::memcpy(&expected[i],&seed,sizeof(seed));
        // High word wins over a larger low word. Each texel starts distinct.
        else if (i<256) expected[i]=(i&1) ? 1u : UINT_MAX-i;
    }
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
        bind(i,images[i].Get(),format);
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
            const UINT offset=256*i+64*y+(wide ? 2 : 4)*x;
            if (wide && !i) {
                const UINT64 value=(2ull<<32)|selector;
                UINT64 before=0,previous=0;
                std::memcpy(&before,&expected[offset],8);
                std::memcpy(&previous,&expected[offset+256],8);
                if (value>before) std::memcpy(&expected[offset],&value,8);
                const UINT64 combined=(before<<1)&~(1ull<<32);
                if (combined>previous) std::memcpy(&expected[offset+256],&combined,8);
            } else if (!wide && i==selected) {
                float oldRed;
                std::memcpy(&oldRed,expected.data()+offset,sizeof(oldRed));
                const float rgba[]{oldRed+float(x),float(y),float(selector),float(i+1)};
                std::memcpy(expected.data()+offset,rgba,sizeof(rgba));
            }
            if (std::memcmp(static_cast<const uint8_t*>(mapped)+4*offset,
                            expected.data()+offset,wide ? sizeof(uint64_t) : 4*sizeof(float))!=0 && exact) {
                std::fprintf(stderr,"image join selector=%u uav=%u x=%u y=%u mismatch\n",selector,i,x,y);
                exact=false;
            }
        }
        pixels->Unmap(0,nullptr);
        if (!exact) return false;
    }
    if (wide) std::puts("PASS: heap CS image UMAX64, both GLC words and non-returning interlock");
    return true;
}

} // namespace pc_compat::test_fixtures
