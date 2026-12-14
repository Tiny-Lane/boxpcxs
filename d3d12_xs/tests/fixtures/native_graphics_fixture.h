#pragma once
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
    Discard32, Discard64, InvalidEmptyPath, IndexedCbv, MissingCbvWait
};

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
    const auto& words = vertex ? vs : ps;
    std::vector<uint32_t> raw((16+code)/4 + words.size() + (cbv ? 10 : 0));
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
        patches[92]=row ? 0x07060504 : green ? 0x04050405 : 0x04050504;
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
    if (cbv) {
        r[10]=code+r[2]; r[12]=r[10]+20; r[14]=r[15]=1;
        const UINT binding[]{3,0,1,3,8, 0x302,0,3,0,0x804};
        std::memcpy(p+r[10]/4,binding,sizeof(binding));
        const UINT psv[]{0x30565350,88,52,0,0,0,0,0,UINT32_MAX,1,0,0,0,0,0,0,
                         1,24,2,1,3,3,13,0};
        return AttachComputePsv(PackNativeShader(raw,1),psv);
    }
    return PackNativeShader(raw, vertex ? 1 : 0);
}

inline bool CheckNativeColor(ID3D12PipelineState* pipeline, ID3D12RootSignature* root, UINT expected,
                             NativeLinkCase link=NativeLinkCase::Single)
{
    const bool sparse=link==NativeLinkCase::SparseTargets;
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
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,sparse ? 3u : 1u};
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
    list->SetGraphicsRootSignature(root);
    ComPtr<ID3D12DescriptorHeap> viewHeap;
    ComPtr<ID3D12Resource> constants;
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
    list->OMSetRenderTargets(sparse ? 3 : 1,&rtv,TRUE,nullptr);
    const D3D12_VIEWPORT viewport{0,0,size,size,0,1};
    const D3D12_RECT rect{0,0,size,size};
    list->RSSetViewports(1,&viewport);
    list->RSSetScissorRects(1,&rect);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3,1,0,0);
    auto barrier = TransitionBarrier(color.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE);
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
        const auto want = killed ? 0xffff0000u : expected ? expected : gradient;
        if (ok && actual != want) std::fprintf(stderr,"pixel (%u,%u) expected %08X got %08X\n",x,y,want,actual);
        ok &= actual==want;
        if (sparse) ok &= static_cast<const UINT*>(pixels)[(y+size)*pitch/4+x]==0xff00ff00u;
    }
    const D3D12_RANGE none{};
    readback->Unmap(0,&none);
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
    for (Case link : {Case::Multiple, Case::MissingExport, Case::DuplicateExport,
                      Case::UnknownParameter, Case::WrongRows, Case::DuplicateRow,
                      Case::DuplicateAttribute, Case::MaskedChannel, Case::MismatchedPair,
                      Case::ReplacedBarycentric, Case::PixelPosition, Case::InvalidFlatSource,
                      Case::SparseTargets, Case::OverlappingPatch, Case::Quad, Case::MissingQuadWait,
                      Case::Discard32, Case::Discard64, Case::InvalidEmptyPath, Case::IndexedCbv,
                      Case::MissingCbvWait, Case::Multiple}) {
        bytes=base;
        auto* selectedRoot=(link==Case::IndexedCbv || link==Case::MissingCbvWait) ? withCbv.Get() : root;
        std::memcpy(bytes.data()+8,&selectedRoot,sizeof(selectedRoot));
        const bool sparse=link==Case::SparseTargets || link==Case::OverlappingPatch;
        if (sparse) {
            const UINT count=3;
            const DXGI_FORMAT formats[]{DXGI_FORMAT_R8G8B8A8_UNORM,DXGI_FORMAT_R8G8B8A8_UNORM};
            std::memcpy(bytes.data()+0x288,formats,sizeof(formats));
            std::memcpy(bytes.data()+0x2a4,&count,sizeof(count));
        }
        const auto vs = NativeGraphicsShader(true,false,false,31,link);
        const auto ps = NativeGraphicsShader(false,false,false,31,link);
        const D3D12_SHADER_BYTECODE vertex{vs.data(),vs.size()}, pixel{ps.data(),ps.size()};
        std::memcpy(bytes.data()+0x18,&vertex,sizeof(vertex));
        std::memcpy(bytes.data()+0x30,&pixel,sizeof(pixel));
        const auto original = bytes;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
        const auto hr = create(device,&stream,IID_PPV_ARGS(&pipeline));
        const bool valid = link==Case::Multiple || link==Case::PixelPosition ||
                           link==Case::SparseTargets || link==Case::Quad ||
                           link==Case::Discard32 || link==Case::Discard64 || link==Case::IndexedCbv;
        if (bytes != original || (valid ?
            FAILED(hr) || !pipeline || !CheckNativeColor(pipeline.Get(),selectedRoot,0,link) :
            hr != DXGI_ERROR_UNSUPPORTED || pipeline)) {
            std::fprintf(stderr,"FAIL: multi-row linkage case %u hr=0x%08lX\n",unsigned(link),hr);
            return false;
        }
    }
    std::puts("PASS: sparse VS/PS rows, P0 and center interpolation, indexed CBV, position, quad, wave32/64 discard and MRT readback");
    return true;
}

} // namespace pc_compat::test_fixtures
