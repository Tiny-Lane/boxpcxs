#pragma once

#include "native_graphics_fixture.h"

namespace pc_compat::test_fixtures {

enum class PackedCase { Gradient, Clipped, WidthMismatch, ReadPadding, BadClipMask, SwappedClipRow,
                        BadMode, OtherHalfOp, LiveMode, ConditionalMode,
                        Coverage, MissingKill, NullColor, NullDepth,
                        Complement, MissingComplement, EscapedScalar, DirectArm, BadRestore,
                        LocalMask, CrossedJoin, InnerRestore, ProducerClip, ProducerClipNegative,
                        NestedKill, NestedBypass, BadNestedRestore, BadNestedExit,
                        DelayedVote, DelayedInverseVote, ReplacedVote,
                        ConditionalKill, LostCoverage, LiveParent, StaleParent };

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
        mode==PackedCase::Clipped || mode==PackedCase::ProducerClipNegative ? 0x7e1c02f3u : 0x7e1c02f2u,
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
    const bool coverage=mode==PackedCase::Coverage || mode==PackedCase::MissingKill ||
                        mode==PackedCase::NullColor || mode==PackedCase::NullDepth;
    const bool simple=mode==PackedCase::ConditionalKill || mode==PackedCase::LostCoverage;
    const bool nested=simple || mode==PackedCase::NestedKill || mode==PackedCase::NestedBypass ||
                      mode==PackedCase::BadNestedRestore || mode==PackedCase::BadNestedExit;
    const bool vote=mode==PackedCase::DelayedVote || mode==PackedCase::DelayedInverseVote ||
                    mode==PackedCase::ReplacedVote;
    const bool parent=mode==PackedCase::LiveParent || mode==PackedCase::StaleParent;
    const bool live=mode==PackedCase::LiveMode || coverage || nested || vote || parent;
    if (!vertex && parent) {
        // A nested test selects no remaining pixels after the red kill.
        // Restoring s[14:15] must bring back the three live columns.
        // After a second kill that same save would revive discarded rows.
        ps.insert(ps.end()-3,{0xbe8e047e});
        if (mode==PackedCase::StaleParent) {
            ps.insert(ps.end()-3,{0x7c220aff,0x3f000000,0x8a8a7e0a,0xbf840007,0x87fe0a0a,
                                  0x7c2208ff,0x3e800000,0xbefe040e});
        } else {
            ps.insert(ps.end()-3,{0x7c2208ff,0x3e800000,0xbf880001,0x7e080280,0xbefe040e});
        }
    }
    if (!vertex && vote) {
        // Both EXEC & EXEC and EXEC & ~0 vote true on a live wave.
        // A wait and an independent vector MOV preserve that proof.
        // A fresh OR into VCC does not inherit it.
        const bool inverse=mode==PackedCase::DelayedInverseVote;
        ps.insert(ps.end()-3,{0xbf068080,inverse ? 0x85807e80u : 0x8580807eu,
                              inverse ? 0x8aea007eu : 0x87ea007eu,
                              0xbf8c3f70,mode==PackedCase::ReplacedVote ? 0x88ea0000u : 0x7e180304u,
                              0xbf820000,0xbf870001,0x7e080280});
    }
    if (!vertex && nested) {
        // Save coverage before WQM. A scalar bypass must preserve every
        // sample. Its other arm narrows twice, then removes red > .25.
        ps.insert(ps.begin(),{0xbe8a047e,0xbefe0a7e});
        if (simple) {
            // The bypass has no s[14:15]. A conditional kill must
            // update the original coverage mask in s[10:11].
            ps.insert(ps.end()-3,{0xbf068080,0xbf840009,0xbe8c047e,0x7c2208ff,0x3e800000,
                                  mode==PackedCase::LostCoverage ? 0x8a8e7e0au : 0x8a8a7e0au,
                                  0xbf840008,0xbe840a0a,0x87fe047e,0xbe840a0a,0x87fe040c,0x87fe0a7e});
        } else ps.insert(ps.end()-3,{mode==PackedCase::NestedBypass ? 0xbf068180u : 0xbf068080u,
                              0xbf840010,0xbe8c047e,0x7c2208ff,0x3e800000,0xbf88000a,
                              0xbe820380,0xbf068002,0x8580807e,0xbe802400,0x8a8a7e0a,
                              mode==PackedCase::BadNestedExit ? 0xbf84000bu : 0xbf84000au,
                              0xbe840a0a,0x87fe047e,0xbe840a0a,
                              mode==PackedCase::BadNestedRestore ? 0x87fe0402u : 0x87fe0400u,
                              0xbe800a0a,0x87fe000c,0x87fe0a7e});
        ps.insert(ps.end(),{0xbefe040a,0xf8001890,0u,0xbf810000});
    }
    if (!vertex && (mode==PackedCase::LocalMask || mode==PackedCase::CrossedJoin ||
                    mode==PackedCase::InnerRestore)) {
        // Red > .25 includes five columns, but a second CMPX requiring
        // red > 1 removes all of them. Writing zero would break the
        // gradient if the narrower predicate were ignored.
        ps.insert(ps.end()-3,{0x7e180304,0xbf068080,
                              mode==PackedCase::CrossedJoin ? 0xbf840008u : 0xbf840009u,
                              0xbe8a047e,0x7c2208ff,0x3e800000,0xbf880004,
                              0xbe8c047e,0x7c2208ff,0x3f800000,0x7e180280,
                              mode==PackedCase::InnerRestore ? 0xbefe040cu : 0xbefe040au,0x7e08030c});
    }
    if (!vertex && (mode==PackedCase::DirectArm || mode==PackedCase::BadRestore)) {
        // A literal looking exactly like the restore must not terminate
        // the short, branch-free ALU sequence. Another saved pair cannot
        // substitute for the one used to construct the opposite mask.
        ps.insert(ps.end()-3,{0xbe8a047e,0xbe8c047e,0x7c2208ff,0x3e800000,0x7e180304,
                              0x8afe7e0a,0x7e2202ff,0xbefe040a,0x06180880,
                              mode==PackedCase::BadRestore ? 0xbefe040cu : 0xbefe040au,0x7e08030c});
    }
    if (!vertex && (mode==PackedCase::Complement || mode==PackedCase::MissingComplement ||
                    mode==PackedCase::EscapedScalar)) {
        // Both partitions must define v12. Only the second partition
        // sees s2, and EXECZ can bypass its scalar initialization.
        ps.insert(ps.end()-3,{0xbe8a047e,0x7c2208ff,0x3e800000,0x7e180304,
                              0x8afe7e0a,0xbf880003,0xbe8203ff,0u,
                              mode==PackedCase::MissingComplement ? 0xbf800000u : 0x06180802u,
                              0xbefe040a,mode==PackedCase::EscapedScalar ? 0x06081802u : 0x7e08030cu});
    }
    if (!vertex && !nested && (live || mode==PackedCase::ConditionalMode)) {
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
        if (coverage) {
            if (mode!=PackedCase::NullColor) io[0x13c/4]=0;
            if (mode==PackedCase::MissingKill) io[0x138/4]=0x10;
            if (mode==PackedCase::NullDepth) io[0x138/4]|=1;
            patch[91]=0xf8001890;
            patch[92]=0;
        }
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
    // The PS declares only position and the packed rows. The producer's
    // POS1 still controls clipping even without a PS clip interpolator.
    if (!vertex && (mode==PackedCase::ProducerClip || mode==PackedCase::ProducerClipNegative))
        chunk[2]=3;
    std::memcpy(chunk+2+first/4,names,sizeof(names));
    return AttachComputePsv(PackNativeShader(raw,vertex ? 1 : 0),chunk);
}

// EXP_NULL writes no color. An occlusion query observes the surviving
// samples, unlike an unchanged render target which also passes a no-op.
inline bool CheckPackedCoverage(ID3D12Device* device,ID3D12PipelineState* pipeline,ID3D12RootSignature* root)
{
    using Microsoft::WRL::ComPtr;
    ID3D12Pageable* unwrapped=nullptr;
    CommandQueueFixture queue;
    if (!scarlett_pipeline::GraphicsPipelineView::TryUnwrapPageable(pipeline,unwrapped) || !unwrapped ||
        FAILED(queue.Initialize(device)) ||
        FAILED(queue.BeginRecording(static_cast<ID3D12PipelineState*>(unwrapped)))) return false;
    const D3D12_QUERY_HEAP_DESC query{D3D12_QUERY_HEAP_TYPE_OCCLUSION,1};
    const D3D12_DESCRIPTOR_HEAP_DESC rtvs{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1};
    const auto props=HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const auto rt=Texture2DDesc(8,8,DXGI_FORMAT_R8G8B8A8_UNORM,1,1,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    ComPtr<ID3D12QueryHeap> queries;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> color, readback;
    if (FAILED(device->CreateQueryHeap(&query,IID_PPV_ARGS(&queries))) ||
        FAILED(device->CreateDescriptorHeap(&rtvs,IID_PPV_ARGS(&heap))) ||
        FAILED(device->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&rt,
            D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(&color))) ||
        FAILED(CreateCommittedBuffer(device,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST,
                                     sizeof(UINT64),readback))) return false;
    const auto rtv=heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(color.Get(),nullptr,rtv);
    auto* list=queue.List();
    list->SetGraphicsRootSignature(root);
    list->OMSetRenderTargets(1,&rtv,TRUE,nullptr);
    const D3D12_VIEWPORT viewport{0,0,8,8,0,1};
    const D3D12_RECT rect{0,0,8,8};
    list->RSSetViewports(1,&viewport);
    list->RSSetScissorRects(1,&rect);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->BeginQuery(queries.Get(),D3D12_QUERY_TYPE_OCCLUSION,0);
    list->DrawInstanced(3,1,0,0);
    list->EndQuery(queries.Get(),D3D12_QUERY_TYPE_OCCLUSION,0);
    list->ResolveQueryData(queries.Get(),D3D12_QUERY_TYPE_OCCLUSION,0,1,readback.Get(),0);
    void* mapped=nullptr;
    if (FAILED(queue.SubmitAndWait()) || FAILED(readback->Map(0,nullptr,&mapped))) return false;
    const UINT64 samples=*static_cast<const UINT64*>(mapped);
    const D3D12_RANGE none{};
    readback->Unmap(0,&none);
    return samples==3*8; // red <= .25 in exactly the three leftmost columns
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
                   Case::LiveMode,Case::ConditionalMode,Case::Coverage,Case::MissingKill,
                   Case::NullColor,Case::NullDepth,Case::Complement,Case::MissingComplement,
                   Case::EscapedScalar,Case::DirectArm,Case::BadRestore,
                   Case::LocalMask,Case::CrossedJoin,Case::InnerRestore,Case::ProducerClip,Case::ProducerClipNegative,
                   Case::NestedKill,Case::NestedBypass,Case::BadNestedRestore,Case::BadNestedExit,
                   Case::DelayedVote,Case::DelayedInverseVote,Case::ReplacedVote,
                   Case::ConditionalKill,Case::LostCoverage,Case::LiveParent,Case::StaleParent}) {
        const auto vs=PackedVaryingShader(true,mode), ps=PackedVaryingShader(false,mode);
        if (vs.empty() || ps.empty()) return false;
        const D3D12_SHADER_BYTECODE vertex{vs.data(),vs.size()}, pixel{ps.data(),ps.size()};
        std::memcpy(bytes.data()+0x18,&vertex,sizeof(vertex));
        std::memcpy(bytes.data()+0x30,&pixel,sizeof(pixel));
        const D3D12_PIPELINE_STATE_STREAM_DESC stream{bytes.size(),bytes.data()};
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
        const HRESULT hr=create(device,&stream,IID_PPV_ARGS(&pipeline));
        const bool kill=mode==Case::LiveMode || mode==Case::LiveParent || mode==Case::NestedKill ||
                        mode==Case::ConditionalKill ||
                        mode==Case::DelayedVote || mode==Case::DelayedInverseVote;
        const bool valid=mode==Case::Gradient || mode==Case::Clipped || kill ||
                         mode==Case::Coverage || mode==Case::Complement || mode==Case::DirectArm ||
                         mode==Case::LocalMask || mode==Case::ProducerClip || mode==Case::ProducerClipNegative ||
                         mode==Case::NestedBypass;
        if (valid ? (FAILED(hr) || !pipeline || !(mode==Case::Coverage ?
                     CheckPackedCoverage(desktop.Get(),pipeline.Get(),root) :
                     CheckNativeColor(pipeline.Get(),root,mode==Case::Clipped || mode==Case::ProducerClipNegative ?
                         0xffff0000u : 0u,
                         kill ? NativeLinkCase::Discard64 : NativeLinkCase::Single))) :
                    (hr!=DXGI_ERROR_UNSUPPORTED || pipeline)) {
            std::fprintf(stderr,"FAIL: packed signature case %u hr=0x%08lX\n",UINT(mode),hr);
            return false;
        }
    }
    std::puts("PASS: packed half interpolation, RTZ/RNE, 8x8 gradient, 24 live EXP_NULL samples, independent POS1 clip and invalid signatures");
    return true;
}

} // namespace pc_compat::test_fixtures
