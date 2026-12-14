#pragma once

#include "native_graphics_fixture.h"

namespace pc_compat::test_fixtures {

enum class TaskCase {
    Render, Clip, NoChildren, MissingAs, BadStride, BadCarry, BadToken, MissingWord,
    PayloadMismatch, MissingWait, OutOfBounds, MultiWord, BadWideToken, WideOob,
    SplitLaunch, OverlapLaunch, PartialLaunch, ShiftedLaunch,
    DuplicatePayload, ConflictPayload, OrDispatch, OrDispatchOob, DeadPayload
};

inline bool WideTaskPayload(TaskCase mode)
{
    return mode==TaskCase::MultiWord || mode==TaskCase::BadWideToken || mode==TaskCase::WideOob;
}

// Gen9 GDK task instructions from an original one-word payload program:
// p.word=asuint(1.f); DispatchMesh(1,1,1,p). Only the stripped native
// program and PSV are present. No HLSL, LLVM or desktop bytecode fallback.
inline std::vector<uint8_t> NativeTaskShader(TaskCase mode)
{
    std::vector<UINT> ops{
        0xd5807ba0,0x03fe313a,0xa28a0127,0xd5801354,0x03fe2d37,0x82601070,0xbfa00003,
        0xbe860303,0xbe870380,0x81830405,0x8f848806,0x8f068403,0xbe830380,
        0x80040604,0x82058005,0x8f828802,0x7e0e0205,0x80020602,0x82038003,
        0x90808404,0x90018405,0x7e0a0203,0x7e040201,0x7e060200,0x7e080202,
        0x7e020280,0x7e000281,0x7e1002f2,0x7e0c0204,
        0xdc708000,0x007d0806,0xdc788000,0x007d0004,0xbf810000,0xbf9f0000
    };
    UINT lanes=1;
    const bool wide=WideTaskPayload(mode);
    if (wide) {
        // Gen9 eight-word payload with two 16-byte stores. S_OR_B32 sets
        // address bit 4 for the second store. Only payload[5] has positive
        // W, so dropping the load offset clips the entire triangle.
        ops={0xbe860303,0xbe870380,0x81880405,0x8f868806,0x8f038508,
             0x7e0002f3,0x80040306,0x82058007,0x88039004,0x8f068408,0x7e180203,
             0xbe830380,0x7e1e0205,0x8f828802,0x7e1a0205,0x80020602,0x82038003,
             0x90808404,0x90018405,0x7e220203,0x7e0202f3,0x7e0402f3,0x7e0602f3,
             0x7e1c0204,0x7e0802f3,0x7e0a02f2,0x7e0c02f3,0x7e0e02f3,0x7e100281,
             // A corrupt launch record duplicates the high half of the payload token.
             0x7e120280,0x7e140201,mode==TaskCase::BadWideToken ? 0x7e160201u : 0x7e160200u,
             0x7e200202,0xdc788000,0x007d000e,0xdc788000,0x007d040c,0xdc788000,0x007d0810,0xbf810000};
    } else if (mode==TaskCase::NoChildren) {
        // Another register allocation and launch width. SV_GroupID.x is
        // zero on the first group, so no geometry can reach the target.
        lanes=32;
        ops={0xbe860303,0xbe870380,0x81830405,0x8f868806,0x8f048403,0xbe830380,
             0x80060406,0x82078007,0x8f828802,0x7e0c0206,0x80020402,0x82038003,
             0x90808406,0x8104f205,0x90018407,0x7e0a0203,0x7e040201,0x7e060200,
             0x7e100204,0x7e080202,0x7e020280,0x7e000205,0x7e0e0207,
             0xdc708000,0x007d0806,0xdc788000,0x007d0004,0xbf810000};
    }
    if (mode==TaskCase::SplitLaunch || mode==TaskCase::OverlapLaunch ||
        mode==TaskCase::PartialLaunch || mode==TaskCase::ShiftedLaunch) {
        // Write the token first, using an offset in the instruction or
        // in the launch pointer. Reuse v2 before writing the dimensions.
        ops.erase(ops.end()-4,ops.end());
        if (mode==TaskCase::ShiftedLaunch) {
            // s6=s2|8, v[9:10]=s[6,3], GLOBAL_STORE_DWORDX2 v[9:10],v[2:3].
            ops.insert(ops.end(),{0x88068802,0x7e120206,0x7e140203,0xdc748000,0x007d0209});
        } else ops.insert(ops.end(),{0xdc748008,0x007d0204});
        if (mode==TaskCase::OverlapLaunch) ops.insert(ops.end(),{0xdc708008,0x007d0204});
        ops.insert(ops.end(),{0x7e040280,mode==TaskCase::PartialLaunch ? 0xdc708000u : 0xdc748000u,
                              0x007d0004,0xbf810000,0xbf9f0000});
    }
    if (mode==TaskCase::DuplicatePayload || mode==TaskCase::ConflictPayload) {
        // Store to payload[0] again, from either v8=1.f or v0=1u.
        ops.insert(ops.begin()+31,{0xdc708000u,mode==TaskCase::DuplicatePayload ? 0x007d0806u : 0x007d0006u});
    }
    if (mode==TaskCase::OrDispatch || mode==TaskCase::OrDispatchOob) {
        // Preserve (group.x & 3) | 1 or the invalid | 65536 before s5 is reused.
        ops[26]=0x7e00020c;
        if (mode==TaskCase::OrDispatch) ops.insert(ops.begin()+7,{0x870c8305u,0x880c810cu});
        else ops.insert(ops.begin()+7,{0x870c8305u,0x880cff0cu,0x00010000u});
    }
    if (mode==TaskCase::Clip) ops[27]=0x7e1002f3; // W=-1 clips every vertex
    if (mode==TaskCase::BadCarry) ops[14]=0x82058003;
    if (mode==TaskCase::BadToken) ops[22]=0x7e040200;
    if (mode==TaskCase::MissingWord) ops.erase(ops.begin()+29,ops.begin()+31);
    constexpr UINT record=176, code=record+192;
    const auto length=static_cast<UINT>(ops.size()*sizeof(UINT));
    std::vector<UINT> raw((16+code+length)/4);
    raw[0]=0x4d535346; raw[1]=0x101; raw[2]=code+length;
    auto* p=raw.data()+4;
    p[0]=6;
    std::fill(p+2,p+26,0xdeadbeefu);
    p[14]=record; p[15]=0;
    auto* r=p+record/4;
    r[0]=code; r[2]=length; r[5]=5u<<16;
    r[30]=138; r[31]=lanes; r[32]=r[33]=1;
    r[36]=1; r[37]=wide ? 32u : 16u; r[38]=mode==TaskCase::BadStride ? 32u : 16u;
    std::memcpy(p+code/4,ops.data(),length);
    const UINT psv[]{0x30565350,60,52,wide ? 32u : 4u,0,0,0,0,UINT_MAX,14,0,0,lanes,1,1,0,0};
    return AttachComputePsv(PackNativeShader(raw,14),psv);
}

// A four-lane mesh consumes clip W from the hardware task pointer. Changing
// only the AS payload must change the covered pixels even on a cached PSO.
inline std::vector<uint8_t> NativePayloadMesh(TaskCase mode)
{
    constexpr UINT record=112, code=record+84+0x45c;
    const bool wide=WideTaskPayload(mode);
    // GLOBAL_LOAD_DWORDX4 +8 puts payload[2:5] in v[8:11]. Position
    // arithmetic overwrites v[8:10], leaving v11 as the exported clip W.
    const UINT wideLoad=mode==TaskCase::WideOob ? 0xdc388014u : 0xdc388008u;
    std::vector<UINT> ops{
        0xbe82030b,0x87038f0a,0x8f828402,0x7e020202,0x7e040203,
        wide ? wideLoad : mode==TaskCase::OutOfBounds ? 0xdc308004u : 0xdc308000u,
        wide ? 0x087d0001u : 0x0b7d0001u,
        mode==TaskCase::MissingWait ? 0xbf800000u : 0xbf8c3f70u,
        0xbefc03ff,0x1003,0xbf900009,
        0xd7650000,0x000100c1,0xd7660000,0x000200c1,
        0x34020081,0x36020282,0x36000082,0x7e020d01,0x7e000d00,
        0xd54b0008,257u|(244u<<9)|(243u<<18),0xd54b0009,256u|(245u<<9)|(242u<<18),
        0x7e140280,0x7e0802ff,(1u<<10)|(2u<<20),0xf8000941,4,0xf80008cf,0x0b0a0908,0xbf810000
    };
    if (mode==TaskCase::DeadPayload) {
        // Supply W directly and remove all address calculation and loads.
        // The declared AS/MS payload size must still match.
        ops.erase(ops.begin(),ops.begin()+8);
        ops.insert(ops.end()-7,0x7e1602f2);
    }
    const auto length=static_cast<UINT>(ops.size()*sizeof(UINT));
    std::vector<UINT> raw((16+code+length)/4);
    raw[0]=0x4d535346; raw[1]=0x101; raw[2]=code+length;
    auto* p=raw.data()+4;
    p[0]=6;
    std::fill(p+2,p+26,0xdeadbeefu);
    p[18]=record; p[19]=0;
    auto* r=p+record/4;
    r[0]=code; r[2]=length; r[5]=8u<<16; r[20]=12;
    auto* io=r+21;
    io[0x448/4]=4u|(3u<<16);
    io[0x44c/4]=1u|(8u<<16)|(2u<<24);
    std::memcpy(p+code/4,ops.data(),length);
    const UINT bytes=wide ? 32u : mode==TaskCase::PayloadMismatch ? 8u : 4u;
    const UINT psv[]{0x30565350,60,52,0,0,bytes,0x10003,0,UINT_MAX,0x200000d,0,0,4,1,1,0,0};
    return AttachComputePsv(PackNativeShader(raw,13),psv);
}

inline bool CheckNativeAmplification(void* device, auto create, std::array<unsigned char,0x2B0> meshBytes,
                                     ID3D12RootSignature* root)
{
    using Case=TaskCase;
    constexpr UINT tag=0x17; // Scarlett AS, shifted by one on desktop
    std::memcpy(meshBytes.data()+0x58,&tag,sizeof(tag));
    for (auto mode:{Case::Render,Case::Clip,Case::NoChildren,Case::MissingAs,Case::BadStride,
                    Case::BadCarry,Case::BadToken,Case::MissingWord,Case::PayloadMismatch,
                    Case::MissingWait,Case::OutOfBounds,Case::MultiWord,Case::BadWideToken,
                    Case::WideOob,Case::SplitLaunch,Case::OverlapLaunch,Case::PartialLaunch,
                    Case::ShiftedLaunch,Case::DuplicatePayload,Case::ConflictPayload,
                    Case::OrDispatch,Case::OrDispatchOob,Case::DeadPayload,Case::Render}) {
        const auto task=NativeTaskShader(mode), mesh=NativePayloadMesh(mode);
        if (task.empty() || mesh.empty()) return false;
        const D3D12_SHADER_BYTECODE as{task.data(),task.size()}, ms{mesh.data(),mesh.size()};
        std::memcpy(meshBytes.data()+0x18,&ms,sizeof(ms));
        std::memcpy(meshBytes.data()+0x60,&as,sizeof(as));
        std::vector<unsigned char> packed;
        for (auto [begin,end]:{std::pair{0,0x40},std::pair{0x58,0x70},
                               std::pair{0x88,0x260},std::pair{0x278,0x2b0}}) {
            if (begin==0x58 && mode==Case::MissingAs) continue;
            packed.insert(packed.end(),meshBytes.begin()+begin,meshBytes.begin()+end);
        }
        const auto original=packed;
        const D3D12_PIPELINE_STATE_STREAM_DESC stream{packed.size(),packed.data()};
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
        const auto hr=create(device,&stream,IID_PPV_ARGS(&pipeline));
        const bool covered=mode==Case::Render || mode==Case::MultiWord ||
                           mode==Case::SplitLaunch || mode==Case::ShiftedLaunch ||
                           mode==Case::DuplicatePayload || mode==Case::OrDispatch || mode==Case::DeadPayload;
        const bool valid=covered || mode==Case::Clip || mode==Case::NoChildren;
        const UINT color=covered ? 0xff00ff00u : 0xffff0000u;
        if (packed!=original || (valid ?
            FAILED(hr) || !pipeline || !CheckNativeColor(pipeline.Get(),root,color,NativeLinkCase::Single,device,true) :
            hr!=DXGI_ERROR_UNSUPPORTED || pipeline)) {
            std::fprintf(stderr,"FAIL: AS+MS linkage case %u hr=0x%08lX\n",UINT(mode),hr);
            return false;
        }
    }
    std::puts("PASS: guest AS+MS payload, DWORDX4, clip and zero children, 8x8 readback, split launch and payload rejection");
    return true;
}

} // namespace pc_compat::test_fixtures
