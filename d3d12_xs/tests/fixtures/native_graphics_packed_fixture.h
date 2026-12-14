#pragma once

#include "native_graphics_fixture.h"

namespace pc_compat::test_fixtures {

enum class PackedCase { Gradient, Clipped, WidthMismatch, ReadPadding, BadClipMask, SwappedClipRow,
                        BadMode, OtherHalfOp, LiveMode, ConditionalMode };

// One PARAM carries a half3 and a half1. The third component ends a
// dword early, so the following element starts in dword two. The same
// signature is used by the PS, with a different hardware slot number.
inline std::vector<uint8_t> PackedVaryingShader(bool vertex,PackedCase mode)
{
    constexpr UINT record=112, code=4096;
    const UINT vs[]{
        0x34020081,0x36020282,0x36000082,0x7e020d01,0x7e000d00,
        0xd54b0008,257u|(244u<<9)|(243u<<18),0xd54b0009,256u|(245u<<9)|(242u<<18),
        0x7e140280,0x7e1602f2, // Z=0, W=1
        // Both 0.0 and 2.0 have the same upper 16 bits in f32 as in
        // f16. Keep X in the high half, shift Y to the low half.
        0x2c180090,0x7e1a02ff,0x3c000000,
        mode==PackedCase::Clipped ? 0x7e1c02f3u : 0x7e1c02f2u,
        0xf80000cf,0x0b0a0908,0xf80008d1,14, // POS1 controls clipping
        0xf8000227,0x000c0d01,0xf8000211,11, // PARAM1 stays positive
        0xf8000231,10, // same width as the clip parameter, different semantic
        0xbf810000
    };
    const UINT x=mode==PackedCase::ReadPadding ? 0x145u : 0x105u, y=0x85;
    std::vector<UINT> ps{
        0xbefc0308,
        0xd7420004,x|(256u<<9),0xd7420005,y|(256u<<9),
        // P2 reads P1 through src2. Reuse the accumulator for X, then
        // write Y into its high half without corrupting X.
        0xd75a0004,x|(257u<<9)|(260u<<18),
        0xd75a4004,y|(257u<<9)|(261u<<18),
        0xd58b0805,260,0x7e081704, // widen high/low halves separately
        0x060808ff,0xbe800000,0xd5078004,0x208f4,0x7e0a4105,
        // Interpolate the constant zero component with an explicit
        // accumulator 1 + 3/4096. Truncation gives 0x3c00, nearest-even
        // gives 0x3c01. A wrong half or a leaked MODE turns blue on.
        0x7e0c0280,0xd7420007,5u|(256u<<9),0x060e0eff,0x3f801800,
        0xba800881,mode==PackedCase::BadMode ? 1u : 3u,
        mode==PackedCase::OtherHalfOp ? 0x7e101507u : 0xbf800000u,
        0xd75a0006,5u|(257u<<9)|(263u<<18),
        0xba800881,0,0xd75a4006,5u|(257u<<9)|(263u<<18),
        0x7d840cff,0x3c013c00,0xd5010006,242u|(128u<<9)|(106u<<18),
        0x7e0e02f2,0xffffffff,0xffffffff,0xbf810000
    };
    const bool live=mode==PackedCase::LiveMode;
    if (!vertex && (live || mode==PackedCase::ConditionalMode)) {
        const auto at=std::find(ps.begin(),ps.end(),0xba800881u);
        if (at==ps.end()) return {};
        if (live) {
            // Kill red > .25 before the RTZ/RNE pair. The null exit
            // consumes no half values and cannot rejoin this path.
            const auto delta=static_cast<UINT>(ps.end()-at)+1;
            ps.insert(at,{0xbe8a047e,0xbe8c047e,0x7c2208ff,0x3e800000,
                          0x8a8a7e0a,0xbf840000u|delta,0x87fe0a0c});
            ps.insert(ps.end(),{0xbefe040a,0xf8001890,0u,0xbf810000});
        } else {
            // A real join has two reaching rounding modes.
            ps.insert(at,{0xbf068080,0xbf840002});
        }
    }
    const UINT bytes=static_cast<UINT>(vertex ? sizeof(vs) : ps.size()*sizeof(UINT));
    std::vector<UINT> raw((16+code+bytes)/4);
    raw[0]=0x4d535346; raw[1]=0x101; raw[2]=code+bytes;
    auto* p=raw.data()+4;
    p[0]=6;
    std::fill(p+2,p+26,0xdeadbeefu);
    const UINT slot=vertex ? 10 : 12;
    p[slot]=record; p[slot+1]=0;
    auto* r=p+record/4;
    r[0]=code; r[2]=bytes; r[20]=12;
    auto* io=r+21;
    if (vertex) {
        const uint8_t entries[]{6,1,2,1,0,3, 7,3,1,0,0,0, 6,4,3,0,0,0};
        std::memcpy(io+0xc8/4,entries,sizeof(entries));
        io[0x188/4]=3;
        io[0x1a0/4]=mode==PackedCase::BadClipMask ? 0x400003 : 0x400001;
    } else {
        r[5]=8u<<16;
        const uint8_t entry[]{6,1,3,5,0,2,0,0x1a};
        std::memcpy(io+0x24/4,entry,sizeof(entry));
        io[0x124/4]=1; io[0x134/4]=2; io[0x13c/4]=15; io[0x148/4]=2;
        auto* patch=io+0x14c/4;
        for (UINT i=1;i<8;++i) patch[101*i]=UINT_MAX;
        patch[0]=bytes/4-(live ? 7 : 3);
        if (live) io[0x138/4]=0x50;
        patch[91]=0xf800180f; patch[92]=0x07060504;
    }
    std::memcpy(p+code/4,vertex ? vs : ps.data(),bytes);
    constexpr char names[]="SV_Position\0TEXCOORD\0SV_ClipDistance";
    constexpr UINT first=8+5*32, length=first+((sizeof(names)+3)&~3u);
    const UINT width=!vertex && mode==PackedCase::WidthMismatch ? 3u : 1u;
    UINT chunk[2+length/4]{
        vertex ? 0x3147534fu : 0x31475349u,length,5,8,
        0,first,0,1,3,0,15,0,
        0,first+12,0,0,6,1,7,0,
        0,first+12,1,0,6,2,width,0,
        0,first+21,0,2,3,3,1,0,
        0,first+12,2,0,3,4,1,0
    };
    // Keep both physical row masks valid. Only cross-stage matching
    // can distinguish the interpolated clip value from TEXCOORD2.
    if (!vertex && mode==PackedCase::SwappedClipRow)
        std::swap(chunk[4+3*8+5],chunk[4+4*8+5]);
    std::memcpy(chunk+2+first/4,names,sizeof(names));
    return AttachComputePsv(PackNativeShader(raw,vertex ? 1 : 0),chunk);
}

inline bool CheckPackedVaryings(void* device,auto create,ID3D12RootSignature* root,
                                 std::array<unsigned char,0x2b0> bytes)
{
    Microsoft::WRL::ComPtr<ID3D12Device> desktop;
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 caps{};
    if (FAILED(root->GetDevice(IID_PPV_ARGS(&desktop))) ||
        FAILED(desktop->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3,&caps,sizeof(caps)))) return false;
    if (!caps.BarycentricsSupported) {
        std::puts("SKIP: packed interpolation requires SV_Barycentrics");
        return true;
    }
    using Case=PackedCase;
    for (auto mode:{Case::Gradient,Case::Clipped,Case::WidthMismatch,Case::ReadPadding,
                   Case::BadClipMask,Case::SwappedClipRow,Case::BadMode,Case::OtherHalfOp,
                   Case::LiveMode,Case::ConditionalMode}) {
        const auto vs=PackedVaryingShader(true,mode), ps=PackedVaryingShader(false,mode);
        if (vs.empty() || ps.empty()) return false;
        const D3D12_SHADER_BYTECODE vertex{vs.data(),vs.size()}, pixel{ps.data(),ps.size()};
        std::memcpy(bytes.data()+0x18,&vertex,sizeof(vertex));
        std::memcpy(bytes.data()+0x30,&pixel,sizeof(pixel));
        const D3D12_PIPELINE_STATE_STREAM_DESC stream{bytes.size(),bytes.data()};
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
        const HRESULT hr=create(device,&stream,IID_PPV_ARGS(&pipeline));
        const bool valid=mode==Case::Gradient || mode==Case::Clipped || mode==Case::LiveMode;
        if (valid ? (FAILED(hr) || !pipeline ||
                     !CheckNativeColor(pipeline.Get(),root,mode==Case::Clipped ? 0xffff0000u : 0u,
                         mode==Case::LiveMode ? NativeLinkCase::Discard64 : NativeLinkCase::Single)) :
                    (hr!=DXGI_ERROR_UNSUPPORTED || pipeline)) {
            std::fprintf(stderr,"FAIL: packed signature case %u hr=0x%08lX\n",UINT(mode),hr);
            return false;
        }
    }
    std::puts("PASS: packed half interpolation, RTZ/RNE, 8x8 gradient, independent POS1 clip and invalid signatures");
    return true;
}

} // namespace pc_compat::test_fixtures
