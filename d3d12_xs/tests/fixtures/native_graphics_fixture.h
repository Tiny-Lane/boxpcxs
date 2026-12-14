#pragma once
#include "../../d3d12_xs_abi.h"
#include "native_compute_fixture.h"
#include "buffer_readback_fixture.h"
#include "../../scarlett_pipeline_binding.h"
#include <algorithm>
#include <array>

namespace pc_compat::test_fixtures {

// Four group lanes, three vertices, one triangle. The spare lane must
// never index either output. A count past the record's limit is malformed.
inline std::vector<uint8_t> NativeMeshShader(bool overflow=false)
{
    constexpr UINT record=112, code=record+84+0x45c;
    const UINT ops[]{
        0xbefc03ff, overflow ? 0x1004u : 0x1003u, 0xbf900009, // GS_ALLOC_REQ
        0xd7650000,0x000100c1,0xd7660000,0x000200c1, // MBCNT_LO / HI -> group lane
        0x34020081,0x36020282,0x36000082,0x7e020d01,0x7e000d00,
        0xd54b0008,257u|(244u<<9)|(243u<<18),0xd54b0009,256u|(245u<<9)|(242u<<18),
        0x7e140280,0x7e1602f2,0x7e0802ff,(1u<<10)|(2u<<20),
        0xf8000941,4,0xf80008cf,0x0b0a0908,0xbf810000
    };
    std::vector<UINT> raw((16+code+sizeof(ops))/4);
    raw[0]=0x4d535346; raw[1]=0x101; raw[2]=code+sizeof(ops);
    auto* p=raw.data()+4;
    p[0]=6;
    std::fill(p+2,p+26,0xdeadbeefu);
    p[18]=record; p[19]=0;
    auto* r=p+record/4;
    r[0]=code; r[2]=sizeof(ops); r[20]=12;
    auto* io=r+21;
    io[0x448/4]=4u|(3u<<16);
    io[0x44c/4]=1u|(2u<<24);
    std::memcpy(p+code/4,ops,sizeof(ops));
    return PackNativeShader(raw,13);
}

enum class NativeLinkCase {
    Single, Multiple, MissingExport, DuplicateExport, UnknownParameter, WrongRows,
    DuplicateRow, DuplicateAttribute, MaskedChannel, MismatchedPair, ReplacedBarycentric,
    PixelPosition, InvalidFlatSource, OverlappingPatch, SparseTargets, Quad, MissingQuadWait,
    Discard32, Discard64, InvalidEmptyPath, IndexedCbv, MissingCbvWait,
    RootSampler, MisalignedSampler, IndexedStructured, VaryingFirstLane, InvalidStride,
    Loop32, Loop64, VaryingLatch, BadBackEdge, MaskedImage, PendingImage
};

inline bool UsesVertexBufferTable(NativeLinkCase link)
{
    return link==NativeLinkCase::IndexedStructured || link==NativeLinkCase::VaryingFirstLane ||
           link==NativeLinkCase::InvalidStride;
}

inline bool UsesPixelSampler(NativeLinkCase link)
{
    using Case=NativeLinkCase;
    return link==Case::RootSampler || link==Case::MisalignedSampler || link==Case::Loop32 ||
           link==Case::Loop64 || link==Case::VaryingLatch || link==Case::BadBackEdge ||
           link==Case::MaskedImage || link==Case::PendingImage;
}

// Authored register program. Derive an oversized triangle from SV_VertexID
// and replace the PS export slot with a color selected by the caller.
inline std::vector<uint8_t> NativeGraphicsShader(bool vertex, bool green, bool corrupt = false,
                                                 uint8_t row = 0, NativeLinkCase link = NativeLinkCase::Single)
{
    using Case = NativeLinkCase;
    const bool multiple = link != Case::Single;
    const bool position = link == Case::PixelPosition || link == Case::InvalidFlatSource;
    const bool sparse = link == Case::SparseTargets || link == Case::OverlappingPatch;
    const bool kill = link==Case::Discard32 || link==Case::Discard64 || link==Case::InvalidEmptyPath;
    const bool cbv = vertex && (link==Case::IndexedCbv || link==Case::MissingCbvWait);
    const bool structured=vertex && UsesVertexBufferTable(link);
    constexpr uint32_t record = 112, code = 4096;
    constexpr auto mov = [](unsigned dest, unsigned src) { return 0x7e000200u | (dest<<17) | src; };
    constexpr auto fma = [](unsigned v, unsigned scale, unsigned offset) {
        return (256u+v) | (scale<<9) | (offset<<18);
    };
    std::vector<uint32_t> vs{
        0x34020081, 0x36020282, 0x36000082, // x=(id<<1)&2, y=id&2
        0x7e020d01, 0x7e000d00, // convert to float
        0xd54b0008, fma(1,244,243), 0xd54b0009, fma(0,245,242),
        mov(10,128), mov(11,242), 0xf80008cf, 0x0b0a0908, 0xbf810000
    };
    std::vector<uint32_t> ps{
        mov(4,242), mov(5,128), 0xffffffff, 0xffffffff, 0xbf810000
    };
    if (cbv) {
        // Row id+1 supplies position. Both VMEM loads overwrite their
        // indices. UINT_MAX+1 must read OOB, not the nonzero first row.
        vs={0xbe890380,0xf4080004,0xfa000000,mov(8,256),mov(12,193),
            0x34020081,0x36020282,0x36000082,0x7e020d01,0x7e000d00,
            0xbf8cc07f,0xe0382010,0x80000808,0xe0382010,0x80000c0c,
            link==Case::IndexedCbv ? 0xbf8c3f70u : 0xbf8c3f71u,
            0x06161f0b,0xf80008cf,0x0b0a0908,0xbf810000};
    }
    if (structured) {
        // The first DWORD supplies a uniform index bias. Read packed
        // positions by vertex ID and scale both halfwords by two before
        // generating the same clip-space triangle and interpolators.
        vs={0xbe890380,0xf4080004,0xfa000000,0xbf8cc07f,
            0xf4200100,0xfa000000,0xbf8cc07f,mov(6,4),
            link==Case::VaryingFirstLane ? 0x7e0a0500u : 0x7e0a0506u,
            0x4a0c0005,0xe0302000,0x80000606,0xbf8c3f70,
            0x7e020cf9,0x00044606,0x7e000cf9,0x00054606,
            0xd54b0008,fma(1,244,243),0xd54b0009,fma(0,245,242),
            mov(10,128),mov(11,242),0xf80008cf,0x0b0a0908,0xbf810000};
    }
    if (row) {
        // Interpolate the unscaled XY at the pixel center. Apply a literal
        // offset and a saturating multiply on X, and a fractional part on Y.
        vs.pop_back();
        vs.insert(vs.end(), {0xf800020f,0x0b0a0001,0xbf810000});
        ps = {0xbefc0308,0xc8100000,0xc8140100,0xc8110001,0xc8150101,
              0x060808ff,0xbe800000,0xd5078004,0x208f4,0x7e0a4105,
              mov(6,128),mov(7,242),0xffffffff,0xffffffff,0xbf810000};
        if (multiple) {
            // Two sparse rows carry X and Y in their respective first
            // channels. Neither declaration order nor slot number links them.
            vs.resize(vs.size()-3);
            vs.insert(vs.end(), {0xf800021f,0x0b0a0a01}); // PARAM1.x = X
            if (link != Case::MissingExport) {
                const UINT slot = link == Case::DuplicateExport ? 1 : link == Case::UnknownParameter ? 3 : 4;
                vs.insert(vs.end(), {0xf800020fu | (slot<<4),0x0b0a0a00}); // PARAM4.x = Y
            }
            vs.push_back(0xbf810000);
            ps[1] = 0xc8100000 | (2u<<10); // P1 v4, v0, attr2.x
            ps[2] = 0xc8140000 | (5u<<10); // P1 v5, v0, attr5.x
            ps[3] = 0xc8110001 | ((link == Case::MismatchedPair ? 5u : 2u)<<10);
            ps[4] = 0xc8150001 | (5u<<10);
            if (link == Case::ReplacedBarycentric) ps.insert(ps.begin()+3, mov(1,128));
            if (position) {
                // Red still interpolates X. Green comes from position.y
                // (v3 after the center pair) divided by the viewport size.
                // Blue is the provoking vertex's Y, zero only for P0.
                ps={0xbefc0308,ps[1],ps[3],0x060808ff,0xbe800000,0xd5078004,0x208f4,
                    0x0e0a06ff,0x3e000000,link==Case::PixelPosition ? 0xc81a1402u : 0xc81a1401u,
                    mov(7,242),0xffffffff,0xffffffff,0xbf810000};
            }
            if (sparse) ps.insert(ps.end()-1,{0xffffffff,0xffffffff});
            if (link==Case::Quad || link==Case::MissingQuadWait) {
                // Only red > .25 participates. The first selected column
                // has an inactive lane 0 in its quad. All other selected
                // pixels copy the top-left green value to the blue channel.
                ps.insert(ps.end()-3,{0xbe88047e,0xbefe0a7e,0xbe8a047e,
                    0x7c2208ff,0x3e800000,0xbf880003,0xd8d48000,0x06000005,
                    link==Case::Quad ? 0xbf8cc07fu : 0xbf8cc17fu,0xbefe040a,0x87fe087e});
            }
            if (kill) {
                // Subtract selected lanes from the original coverage. The
                // scalar empty edge terminates without any live exports.
                const bool wide=link!=Case::Discard32;
                ps.insert(ps.end()-3,{wide ? 0xbe88047eu : 0xbe88037eu,
                    wide ? 0xbe8a047eu : 0xbe8a037eu,0x7c2208ff,0x3e800000,
                    wide ? 0x8a887e08u : 0x8a087e08u,0xbf840004,
                    wide ? 0x87fe080au : 0x877e080au});
                ps.insert(ps.end(),{wide ? 0xbefe0408u : 0xbefe0308u,
                    link==Case::InvalidEmptyPath ? 0xf800180fu : 0xf8001890u,0u,0xbf810000});
            }
        }
    }
    const bool sample=!vertex && UsesPixelSampler(link);
    if (sample) {
        // Capture root word 1, overwrite the adjacent word with the high
        // half of the SRV table and scale the index to a sampler offset.
        ps={0xbe8f030a,0xbe890380,0xbe8c030b,0xbe8d0380,0xf40c0004,0xfa000000,
            link==Case::MisalignedSampler ? 0x8f0e830fu : 0x8f0e840fu,0xf4080406,0x1c000000,
            mov(0,255),0x3fa00000,mov(1,240),0xbf8cc07f,0xf0800f08,0x00800400,
            0xbf8c3f70,0xffffffff,0xffffffff,0xbf810000};
        if (link==Case::MaskedImage || link==Case::PendingImage) {
            // Green starts at zero. Only the left draw enters the arm
            // and reads G from texel (6,0). The right draw bypasses it.
            ps.insert(ps.end()-3,{mov(5,128),mov(12,134),mov(13,128),
                0xbe90047e,0x7da40880,0xbf880008,
                0xf40c0004,0xfa000000,0xbf8cc07f,0xf0001208,0x0000090c,
                link==Case::PendingImage ? 0xbf8c3f71u : 0xbf8c3f70u,
                0x7d8412f2,0x020a1280,0xbefe0410});
        } else if (link!=Case::RootSampler && link!=Case::MisalignedSampler) {
            // Root word zero chooses between six increments (2 x 3)
            // and the bypass. A wrong count zeros both color channels.
            // Replacing the inner counter after its test invalidates
            // the uniformity assumption only on the second iteration.
            const bool wide=link!=Case::Loop32;
            const UINT intersect=wide ? 0x87ea6a7eu : 0x876a6a7eu;
            ps.insert(ps.begin(),0xbe940309); // s20 = root[0], outside the sampler in s16:19
            ps.insert(ps.end()-3,{mov(16,20),mov(18,128),mov(20,128),
                0xd4c20000,0x00022080,wide ? 0x8a80007eu : 0x8a00007eu,
                wide ? 0xbeea0400u : 0xbeea0300u,0xbf86000c,
                mov(19,128),0x4a282881,0x4a2626ff,1,0x7d822682,intersect,
                link==Case::VaryingLatch ? mov(19,260) : 0xbf800000u,
                link==Case::BadBackEdge ? 0xbf86fffbu : 0xbf86fff9u,
                0x4a242481,0x7d822481,intersect,0xbf86fff4,
                0xd5690010,0x00022086,0x7d842910,0x02080880,0x020a0a80});
        }
    }
    const auto& words = vertex ? vs : ps;
    std::vector<uint32_t> raw((16+code)/4 + words.size() + (cbv || structured ? 10 : sample ? 25 : 0));
    raw[0]=0x4d535346; raw[1]=0x101; raw[2]=static_cast<uint32_t>(raw.size()*4-16);
    auto* p = raw.data()+4;
    p[0]=6;
    for (int i=2; i<26; ++i) p[i]=0xdeadbeef;
    const size_t slot = vertex ? 10 : 12;
    p[slot]=record; p[slot+1]=0;
    auto* r = p+record/4;
    r[0]=code; r[2]=static_cast<uint32_t>(words.size()*4); r[20]=12;
    auto* io = r+21;
    if (vertex && row) {
        io[0x188/4]=1;
        io[0xc8/4]=6u | (row<<8);
        if (multiple) {
            io[0x188/4] = 2;
            const uint8_t entries[]{6,row,1,row,0,0, 6,0,4,0,0,0};
            std::memcpy(io+0xc8/4, entries, sizeof(entries));
        }
    }
    if (!vertex) {
        if (link==Case::Loop32) r[5]|=32;
        if (row) {
            io[0x124/4]=1;
            io[0x24/4]=0x30006u | (row<<8);
            io[0x134/4]=2;
            if (multiple) {
                io[0x124/4] = 2;
                uint8_t entries[]{6,0,1,5,0,0,4,0, 6,row,1,2,0,0,1,0};
                if (link == Case::WrongRows) entries[1] = 1;
                if (link == Case::DuplicateRow) entries[1] = row;
                if (link == Case::DuplicateAttribute) entries[3] = 2;
                if (link == Case::MaskedChannel) entries[2] = 2;
                if (position) { entries[7]=1; io[0x134/4]=0x302; }
                std::memcpy(io+0x24/4, entries, sizeof(entries));
            }
        }
        io[0x13c/4] = 15;
        io[0x148/4] = 2;
        auto* patches = io+0x14c/4;
        for (int i=1; i<8; ++i) patches[i*101]=UINT_MAX;
        patches[0]=static_cast<UINT>(ps.size())-(corrupt ? 1u : 3u);
        patches[91]=0xf800180f;
        patches[92]=(row || sample) ? 0x07060504 : green ? 0x04050405 : 0x04050504;
        if (kill) {
            patches[0]-=4;
            io[0x138/4]=0x50;
            if (link==Case::Discard32) r[5]|=32;
        }
        if (sparse) {
            // Logical slots 0 and 2, densely numbered by the export patches.
            io[0x13c/4]=0xf0f;
            patches[0]-=2;
            patches[91]=0xf800000f;
            patches[101]=patches[0]+(link==Case::SparseTargets ? 2 : 1);
            patches[192]=0xf800181f;
            patches[193]=0x07060706; // constant green, independent of RT0
        }
    }
    std::memcpy(p+code/4,words.data(),words.size()*4);
    if (sample) {
        r[10]=code+r[2]; r[12]=r[10]+60; r[14]=3; r[15]=2;
        const UINT binding[]{3,0,1,3,8, 0,0,2,7,0x109, 6,0,1,0,11,
                             2,0,7,0,0x10904, 0x300,0,3,4,0x808};
        std::memcpy(p+r[10]/4,binding,sizeof(binding));
        const UINT psv[]{0x30565350,112,52,0,0,0,0,0,UINT32_MAX,0,0,0,0,0,0,0,
                         2,24,2,0,7,7,13,0,3,1,3,3,2,0};
        auto blob=AttachComputePsv(PackNativeShader(raw,0),psv);
        if (blob.empty()) return {};
        const UINT feature[]{0x30494653,8,0x04000000,0};
        const UINT offset=static_cast<UINT>(blob.size())+4;
        blob.insert(blob.begin()+40,4,0);
        blob.resize(offset+sizeof(feature));
        const UINT directory[]{offset+UINT(sizeof(feature)),3,44,offset-UINT(sizeof(psv)),offset};
        std::memcpy(blob.data()+24,directory,sizeof(directory));
        std::memcpy(blob.data()+offset,feature,sizeof(feature));
        return blob;
    }
    if (cbv || structured) {
        r[10]=code+r[2]; r[12]=r[10]+20; r[14]=r[15]=1;
        const UINT step=structured ? (link==Case::InvalidStride ? 2u : 4u) : 0u;
        const UINT binding[]{3,0,1,3,8, structured ? 0x300u : 0x302u,0,3,step,0x804};
        std::memcpy(p+r[10]/4,binding,sizeof(binding));
        const UINT psv[]{0x30565350,88,52,0,0,0,0,0,UINT32_MAX,1,0,0,0,0,0,0,
                         1,24,structured ? 5u : 2u,1,3,3,structured ? 12u : 13u,0};
        return AttachComputePsv(PackNativeShader(raw,1),psv);
    }
    return PackNativeShader(raw, vertex ? 1 : 0);
}

// Exercise the wrapped PSO and command-list ABI as well as driver DXIL.
// A blue clear survives if the registry loses the plan and drops the draw.
inline bool RecordGuestTriangle(ID3D12Device* guest, ID3D12Device* desktop, ID3D12PipelineState* pso,
                                  ID3D12RootSignature* root, ID3D12Resource* input, ID3D12Resource* output)
{
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D12DescriptorHeap> views,samplers,targets;
    const auto makeHeap=[&](auto type,UINT count,auto& heap) {
        const D3D12_DESCRIPTOR_HEAP_DESC desc{type,count,type==D3D12_DESCRIPTOR_HEAP_TYPE_RTV ?
            D3D12_DESCRIPTOR_HEAP_FLAG_NONE : D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        return SUCCEEDED(guest->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&heap)));
    };
    if (!makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1,targets)) return false;
    using Start=UINT64(STDMETHODCALLTYPE*)(void*);
    const auto* table=*reinterpret_cast<const FARPROC* const*>(targets.Get());
    const auto cpu=std::bit_cast<Start>(table[9]),gpu=std::bit_cast<Start>(table[10]);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv{cpu(targets.Get())};
    guest->CreateRenderTargetView(output,nullptr,rtv);
    ComPtr<ID3D12CommandSignature> signature;
    ComPtr<ID3D12Resource> arguments;
    const bool buffer=input && input->GetDesc().Dimension==D3D12_RESOURCE_DIMENSION_BUFFER;
    if (buffer) {
        if (!makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1024,views)) return false;
    } else if (input) {
        D3D12_INDIRECT_ARGUMENT_DESC draw{};
        draw.Type=D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
        const D3D12_DRAW_ARGUMENTS triangle{3,1,0,0};
        const D3D12_COMMAND_SIGNATURE_DESC sig{sizeof(triangle),1,&draw};
        if (!makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1024,views) ||
            !makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,4,samplers) ||
            FAILED(guest->CreateCommandSignature(&sig,nullptr,IID_PPV_ARGS(&signature))) ||
            FAILED(CreateSeededUploadBuffer(desktop,&triangle,sizeof(triangle),arguments))) return false;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels=1;
        guest->CreateShaderResourceView(input,&srv,{cpu(views.Get())});
        D3D12_CPU_DESCRIPTOR_HANDLE handle{cpu(samplers.Get())};
        for (auto mode:{D3D12_TEXTURE_ADDRESS_MODE_CLAMP,D3D12_TEXTURE_ADDRESS_MODE_WRAP}) {
            D3D12_SAMPLER_DESC desc{};
            desc.Filter=D3D12_FILTER_MIN_MAG_MIP_POINT;
            desc.AddressU=desc.AddressV=desc.AddressW=mode;
            desc.ComparisonFunc=D3D12_COMPARISON_FUNC_NEVER;
            desc.MaxAnisotropy=1;
            guest->CreateSampler(&desc,handle);
            handle.ptr+=guest->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        }
    }
    using Create=HRESULT(STDMETHODCALLTYPE*)(void*,const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*,ID3D12PipelineState*,REFIID,void**);
    const auto create=std::bit_cast<Create>((*reinterpret_cast<const FARPROC* const*>(guest))[0x248/8]);
    const ScarlettCommandListDesc desc{D3D12_COMMAND_LIST_TYPE_DIRECT,6,1,0};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12Fence> fence;
    D3D12_COMMAND_QUEUE_DESC direct{};
    if (FAILED(guest->CreateCommandQueue(&direct,IID_PPV_ARGS(&queue))) ||
        FAILED(desktop->CreateCommandAllocator(desc.type,IID_PPV_ARGS(&allocator))) ||
        FAILED(desktop->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)))) return false;
    for (UINT attempt=buffer ? 1u : input ? 0u : 2u;attempt<3;++attempt) {
        ComPtr<ID3D12GraphicsCommandList> list;
        if (FAILED(allocator->Reset()) ||
            FAILED(create(guest,&desc,allocator.Get(),nullptr,IID_PPV_ARGS(&list)))) return false;
        ID3D12DescriptorHeap* heaps[]{views.Get(),samplers.Get()};
        // Scarlett places query commands before the heap/root methods.
        // Calling the desktop SetDescriptorHeaps slot would issue BeginQueryX.
        const auto* slots=*reinterpret_cast<const FARPROC* const*>(list.Get());
        using Heaps=void(STDMETHODCALLTYPE*)(void*,UINT,ID3D12DescriptorHeap* const*);
        using Root=void(STDMETHODCALLTYPE*)(void*,const void*);
        using Table=void(STDMETHODCALLTYPE*)(void*,UINT,UINT64);
        using Targets=void(STDMETHODCALLTYPE*)(void*,UINT,const D3D12_CPU_DESCRIPTOR_HANDLE*,
                                               BOOL,const D3D12_CPU_DESCRIPTOR_HANDLE*);
        using Word=void(STDMETHODCALLTYPE*)(void*,UINT,UINT,UINT);
        using Words=void(STDMETHODCALLTYPE*)(void*,UINT,UINT,const void*,UINT);
        using Indirect=void(STDMETHODCALLTYPE*)(void*,void*,UINT,void*,UINT64,void*,UINT64);
        if (buffer) {
            // Keep the byte range constant. The incompatible stride must
            // fail Close even though it converts to the same RAW view.
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.ViewDimension=D3D12_SRV_DIMENSION_BUFFER;
            srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Buffer.StructureByteStride=attempt==1 ? 8u : 4u;
            srv.Buffer.NumElements=32u/srv.Buffer.StructureByteStride;
            guest->CreateShaderResourceView(input,&srv,{cpu(views.Get())});
        }
        if (input) std::bit_cast<Heaps>(slots[0x100/8])(list.Get(),buffer ? 1u : 2u,heaps);
        list->SetPipelineState(pso);
        std::bit_cast<Root>(slots[0x110/8])(list.Get(),root);
        if (input) std::bit_cast<Table>(slots[0x120/8])(list.Get(),0,gpu(views.Get()));
        std::bit_cast<Targets>(slots[0x190/8])(list.Get(),1,&rtv,TRUE,nullptr);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_VIEWPORT vp{0,0,8,8,0,1};
        list->RSSetViewports(1,&vp);
        if (!input || buffer) {
            // Both vertex paths produce the same interpolated gradient.
            const D3D12_RECT full{0,0,8,8};
            list->RSSetScissorRects(1,&full);
            list->DrawInstanced(0,1,0,0);
            list->DrawInstanced(3,0,0,0);
            list->DrawInstanced(3,1,0,0);
        } else for (UINT i=0;i<(attempt==2 ? 2u : 1u);++i) {
            const D3D12_RECT half{LONG(i*4),0,LONG(i*4+4),8};
            const UINT args[]{1-i,attempt==1 ? 3u : i};
            list->RSSetScissorRects(1,&half);
            // A hole in the root block and an unwritten sampler both fail Close.
            if (!attempt) std::bit_cast<Word>(slots[0x130/8])(list.Get(),1,i,1);
            else std::bit_cast<Words>(slots[0x140/8])(list.Get(),1,2,args,0);
            if (i || attempt==1)
                std::bit_cast<Indirect>(slots[0x1E8/8])(list.Get(),signature.Get(),1,arguments.Get(),0,nullptr,0);
            else list->DrawInstanced(3,1,0,0);
        }
        const auto hr=list->Close();
        if (attempt<2 && hr==E_NOTIMPL) continue;
        if (attempt!=2 || FAILED(hr)) {
            std::fprintf(stderr,"FAIL: guest graphics attempt %u Close=0x%08lx\n",attempt,hr);
            return false;
        }
        ID3D12CommandList* submitted[]{list.Get()};
        queue->ExecuteCommandLists(1,submitted);
        using Signal=HRESULT(STDMETHODCALLTYPE*)(void*,ID3D12Fence*,UINT64);
        const auto signal=std::bit_cast<Signal>((*reinterpret_cast<const FARPROC* const*>(queue.Get()))[0x80/8]);
        HANDLE done=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        if (!done) return false;
        const bool ok=SUCCEEDED(signal(queue.Get(),fence.Get(),1)) &&
            SUCCEEDED(fence->SetEventOnCompletion(1,done)) && WaitForSingleObject(done,10000)==WAIT_OBJECT_0 &&
            fence->GetCompletedValue()==1 && SUCCEEDED(desktop->GetDeviceRemovedReason());
        CloseHandle(done);
        return ok;
    }
    return false;
}

inline bool CheckNativeColor(ID3D12PipelineState* pipeline, ID3D12RootSignature* root, UINT expected,
                             NativeLinkCase link=NativeLinkCase::Single, void* guest=nullptr)
{
    const bool sparse=link==NativeLinkCase::SparseTargets;
    const bool sample=UsesPixelSampler(link);
    const bool structured=link==NativeLinkCase::IndexedStructured;
    const bool guestDraw=sample || structured || (guest && link==NativeLinkCase::Multiple);
    using Microsoft::WRL::ComPtr;
    ID3D12Pageable* unwrapped = nullptr;
    if (!scarlett_pipeline::GraphicsPipelineView::TryUnwrapPageable(pipeline, unwrapped) || !unwrapped)
        return false;
    auto* pso = static_cast<ID3D12PipelineState*>(unwrapped);
    ComPtr<ID3D12Device> device;
    if (FAILED(pso->GetDevice(IID_PPV_ARGS(&device)))) return false;
    CommandQueueFixture queue;
    if (FAILED(queue.Initialize(device.Get())) || FAILED(queue.BeginRecording(pso))) return false;
    constexpr UINT size = 8, pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    const auto props = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const auto texture = Texture2DDesc(size,size,DXGI_FORMAT_R8G8B8A8_UNORM,1,1,
                                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,sparse ? 3u : sample ? 2u : 1u};
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> color, second, readback;
    const D3D12_CLEAR_VALUE clear{texture.Format, {0,0,1,1}};
    if (FAILED(device->CreateDescriptorHeap(&heapDesc,IID_PPV_ARGS(&heap))) ||
        FAILED(device->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&texture,
            D3D12_RESOURCE_STATE_RENDER_TARGET,&clear,IID_PPV_ARGS(&color))) ||
        FAILED(CreateCommittedBuffer(device.Get(),D3D12_HEAP_TYPE_READBACK,
            D3D12_RESOURCE_STATE_COPY_DEST,pitch*size*(sparse ? 2u : 1u),readback))) return false;
    const auto rtv = heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(color.Get(),nullptr,rtv);
    auto* list = queue.List();
    list->ClearRenderTargetView(rtv,clear.Color,0,nullptr);
    if (!guestDraw) list->SetGraphicsRootSignature(root);
    ComPtr<ID3D12DescriptorHeap> viewHeap;
    ComPtr<ID3D12Resource> constants;
    if (sample) {
        // Red left half, green right half. At U=1.25 wrapping reads
        // red and clamping reads green, without a second PSO.
        if (FAILED(device->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&texture,
                D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(&second)))) return false;
        const D3D12_CPU_DESCRIPTOR_HANDLE target{
            rtv.ptr+device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)};
        device->CreateRenderTargetView(second.Get(),nullptr,target);
        const FLOAT red[]{1,0,0,1},green[]{0,1,0,1};
        const D3D12_RECT right{size/2,0,size,size};
        list->ClearRenderTargetView(target,red,0,nullptr);
        list->ClearRenderTargetView(target,green,1,&right);
        auto ready=TransitionBarrier(second.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1,&ready);
    }
    if (structured) {
        const UINT data[]{2,UINT_MAX,0,1,0x10000,UINT_MAX,UINT_MAX,UINT_MAX};
        if (FAILED(CreateSeededUploadBuffer(device.Get(),data,sizeof(data),second))) return false;
    }
    if (guestDraw) {
        auto ready=TransitionBarrier(color.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1,&ready);
        if (!guest || FAILED(queue.SubmitAndWait()) ||
            !RecordGuestTriangle(static_cast<ID3D12Device*>(guest),device.Get(),pipeline,root,
                                   second.Get(),color.Get()) || FAILED(queue.BeginRecording())) return false;
        list=queue.List();
    }
    if (link==NativeLinkCase::IndexedCbv) {
        const float values[64]{0,0,0,2, -1,1,0,1, 3,1,0,1, -1,-3,0,1};
        const D3D12_DESCRIPTOR_HEAP_DESC views{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1,
                                               D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        if (FAILED(CreateSeededUploadBuffer(device.Get(),values,sizeof(values),constants)) ||
            FAILED(device->CreateDescriptorHeap(&views,IID_PPV_ARGS(&viewHeap)))) return false;
        const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{constants->GetGPUVirtualAddress(),sizeof(values)};
        device->CreateConstantBufferView(&cbv,viewHeap->GetCPUDescriptorHandleForHeapStart());
        list->SetDescriptorHeaps(1,viewHeap.GetAddressOf());
        list->SetGraphicsRootDescriptorTable(0,viewHeap->GetGPUDescriptorHandleForHeapStart());
    }
    if (sparse) {
        if (FAILED(device->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&texture,
                D3D12_RESOURCE_STATE_RENDER_TARGET,&clear,IID_PPV_ARGS(&second)))) return false;
        const auto stride=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_RENDER_TARGET_VIEW_DESC nullView{texture.Format,D3D12_RTV_DIMENSION_TEXTURE2D};
        device->CreateRenderTargetView(nullptr,&nullView,{rtv.ptr+stride});
        const D3D12_CPU_DESCRIPTOR_HANDLE target{rtv.ptr+2*stride};
        device->CreateRenderTargetView(second.Get(),nullptr,target);
        list->ClearRenderTargetView(target,clear.Color,0,nullptr);
    }
    if (!guestDraw) list->OMSetRenderTargets(sparse ? 3 : 1,&rtv,TRUE,nullptr);
    const D3D12_VIEWPORT viewport{0,0,size,size,0,1};
    const D3D12_RECT rect{0,0,size,size};
    list->RSSetViewports(1,&viewport);
    list->RSSetScissorRects(1,&rect);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (!guestDraw) list->DrawInstanced(3,1,0,0);
    auto barrier = TransitionBarrier(color.Get(),guestDraw ? D3D12_RESOURCE_STATE_COMMON :
                                      D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1,&barrier);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(),D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint.Footprint = {texture.Format,size,size,1,pitch};
    D3D12_TEXTURE_COPY_LOCATION src{color.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    if (sparse) {
        barrier=TransitionBarrier(second.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1,&barrier);
        src.pResource=second.Get();
        dst.PlacedFootprint.Offset=pitch*size;
        list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    }
    if (FAILED(queue.SubmitAndWait())) return false;
    void* pixels = nullptr;
    if (FAILED(readback->Map(0,nullptr,&pixels))) return false;
    bool ok = true;
    for (UINT y=0; y<size; ++y) for (UINT x=0; x<size; ++x) {
        // The oversized triangle covers all pixels. Quantize each channel
        // separately, matching the UNORM render target.
        const auto unit = [](int value) { return std::clamp((value*255+8)/16,0,255); };
        const UINT blue=link==NativeLinkCase::Quad && x>=4 ? unit(2*(y&~1u)+1) : 0;
        const UINT gradient = 0xff000000u | (blue<<16) | (unit(2*y+1)<<8) | unit(4*x-6);
        const auto actual = static_cast<const UINT*>(pixels)[y*pitch/4+x];
        const bool killed=(link==NativeLinkCase::Discard32 || link==NativeLinkCase::Discard64) && x>=3;
        const auto want = sample ? (x<4 ? 0xff00ff00u : 0xff0000ffu) :
                          killed ? 0xffff0000u : expected ? expected : gradient;
        if (ok && actual != want) std::fprintf(stderr,"pixel (%u,%u) expected %08X got %08X\n",x,y,want,actual);
        ok &= actual==want;
        if (sparse) ok &= static_cast<const UINT*>(pixels)[(y+size)*pitch/4+x]==0xff00ff00u;
    }
    const D3D12_RANGE none{};
    readback->Unmap(0,&none);
    if (ok && link==NativeLinkCase::RootSampler)
        std::puts("PASS: Scarlett Draw and ExecuteIndirect, root constant hole and unwritten sampler rejection, 32 clamp and 32 wrap pixels");
    return ok;
}

// Reuse the caller's stream layout, but never retain or change its bytecode.
inline bool CheckNativeVaryings(void* device, auto create, ID3D12RootSignature* root,
                                std::array<unsigned char,0x2B0> bytes, auto createRoot, auto serialize)
{
    using Case = NativeLinkCase;
    const auto base=bytes;
    const D3D12_PIPELINE_STATE_STREAM_DESC stream{bytes.size(),bytes.data()};
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_CBV,1,3,1,0};
    D3D12_ROOT_PARAMETER table{};
    table.ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.DescriptorTable={1,&range};
    table.ShaderVisibility=D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    desc.Version=D3D_ROOT_SIGNATURE_VERSION_1_0;
    desc.Desc_1_0={1,&table};
    Microsoft::WRL::ComPtr<ID3DBlob> blob;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> withCbv;
    if (FAILED(serialize(&desc,blob.GetAddressOf(),nullptr)) ||
        FAILED(createRoot(device,0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&withCbv))))
        return false;
    D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,3,1,0};
    table.DescriptorTable={1,&srv};
    Microsoft::WRL::ComPtr<ID3D12RootSignature> withSrv;
    if (FAILED(serialize(&desc,blob.ReleaseAndGetAddressOf(),nullptr)) ||
        FAILED(createRoot(device,0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&withSrv))))
        return false;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].DescriptorTable={1,&srv};
    params[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants={7,0,2};
    desc.Desc_1_0={2,params,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED};
    Microsoft::WRL::ComPtr<ID3D12RootSignature> withSampler;
    if (FAILED(serialize(&desc,blob.ReleaseAndGetAddressOf(),nullptr)) ||
        FAILED(createRoot(device,0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&withSampler))))
        return false;
    for (Case link : {Case::Multiple, Case::MissingExport, Case::DuplicateExport,
                      Case::UnknownParameter, Case::WrongRows, Case::DuplicateRow,
                      Case::DuplicateAttribute, Case::MaskedChannel, Case::MismatchedPair,
                      Case::ReplacedBarycentric, Case::PixelPosition, Case::InvalidFlatSource,
                      Case::SparseTargets, Case::OverlappingPatch, Case::Quad, Case::MissingQuadWait,
                      Case::Discard32, Case::Discard64, Case::InvalidEmptyPath, Case::IndexedCbv,
                      Case::MissingCbvWait, Case::RootSampler, Case::MisalignedSampler,
                      Case::Loop32, Case::Loop64, Case::VaryingLatch, Case::BadBackEdge,
                      Case::MaskedImage, Case::PendingImage,
                      Case::IndexedStructured, Case::VaryingFirstLane, Case::InvalidStride, Case::Multiple}) {
        bytes=base;
        auto* selectedRoot=(link==Case::IndexedCbv || link==Case::MissingCbvWait) ? withCbv.Get() : root;
        const bool sample=UsesPixelSampler(link);
        if (sample) selectedRoot=withSampler.Get();
        if (UsesVertexBufferTable(link)) selectedRoot=withSrv.Get();
        std::memcpy(bytes.data()+8,&selectedRoot,sizeof(selectedRoot));
        const bool sparse=link==Case::SparseTargets || link==Case::OverlappingPatch;
        if (sparse) {
            const UINT count=3;
            const DXGI_FORMAT formats[]{DXGI_FORMAT_R8G8B8A8_UNORM,DXGI_FORMAT_R8G8B8A8_UNORM};
            std::memcpy(bytes.data()+0x288,formats,sizeof(formats));
            std::memcpy(bytes.data()+0x2a4,&count,sizeof(count));
        }
        const auto vs = NativeGraphicsShader(true,false,false,sample ? 0 : 31,link);
        const auto ps = NativeGraphicsShader(false,false,false,sample ? 0 : 31,link);
        const D3D12_SHADER_BYTECODE vertex{vs.data(),vs.size()}, pixel{ps.data(),ps.size()};
        std::memcpy(bytes.data()+0x18,&vertex,sizeof(vertex));
        std::memcpy(bytes.data()+0x30,&pixel,sizeof(pixel));
        const auto original = bytes;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
        const auto hr = create(device,&stream,IID_PPV_ARGS(&pipeline));
        const bool valid = link==Case::Multiple || link==Case::PixelPosition ||
                           link==Case::SparseTargets || link==Case::Quad ||
                           link==Case::Discard32 || link==Case::Discard64 || link==Case::IndexedCbv ||
                           link==Case::RootSampler || link==Case::IndexedStructured ||
                           link==Case::Loop32 || link==Case::Loop64 || link==Case::MaskedImage;
        if (bytes != original || (valid ?
            FAILED(hr) || !pipeline || !CheckNativeColor(pipeline.Get(),selectedRoot,0,link,device) :
            hr != DXGI_ERROR_UNSUPPORTED || pipeline)) {
            std::fprintf(stderr,"FAIL: multi-row linkage case %u hr=0x%08lX\n",unsigned(link),hr);
            return false;
        }
    }
    std::puts("PASS: sparse VS/PS rows, indexed CBV and structured SRV, uniform READFIRSTLANE, SDWA scaling, P0 and center interpolation, position, quad, wave32/64 loops, masked image, discard and MRT readback");
    return true;
}

} // namespace pc_compat::test_fixtures
